use crate::device::ConnectedDevice;
use std::collections::VecDeque;
use std::fs::{self, File};
use std::io::{BufRead, BufReader, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{Arc, OnceLock};
use std::time::UNIX_EPOCH;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum LogFilter {
    All,
    ErrorsFaults,
    GpuMetal,
    DisplayKms,
    CpuPerf,
    NonPac,
    TouchInput,
}

impl LogFilter {
    pub const ALL_CHIPS: &'static [LogFilter] = &[
        LogFilter::All,
        LogFilter::ErrorsFaults,
        LogFilter::GpuMetal,
        LogFilter::DisplayKms,
        LogFilter::CpuPerf,
        LogFilter::NonPac,
        LogFilter::TouchInput,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::All => "All",
            Self::ErrorsFaults => "Errors",
            Self::GpuMetal => "GPU",
            Self::DisplayKms => "Display",
            Self::CpuPerf => "CPU/Perf",
            Self::NonPac => "Non-PAC",
            Self::TouchInput => "Input",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LogSeverity {
    Error,
    Warning,
    Info,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct CategoryFlags {
    pub error_fault: bool,
    pub gpu_metal: bool,
    pub display_kms: bool,
    pub cpu_perf: bool,
    pub non_pac: bool,
    pub touch_input: bool,
}

impl CategoryFlags {
    pub fn matches(&self, filter: LogFilter) -> bool {
        match filter {
            LogFilter::All => true,
            LogFilter::ErrorsFaults => self.error_fault,
            LogFilter::GpuMetal => self.gpu_metal,
            LogFilter::DisplayKms => self.display_kms,
            LogFilter::CpuPerf => self.cpu_perf,
            LogFilter::NonPac => self.non_pac,
            LogFilter::TouchInput => self.touch_input,
        }
    }
}

#[derive(Debug, Clone)]
pub struct LogEntry {
    pub line_no: usize,
    /// Shared: a visible row, a snapshot or a copy takes the text by refcount, never a copy.
    pub text: Arc<str>,
    pub severity: LogSeverity,
    pub flags: CategoryFlags,
}

impl LogEntry {
    pub fn parse(line_no: usize, text: impl Into<String>) -> Self {
        let text: String = text.into();
        let (severity, flags) = classify_log_line(&text);
        Self { line_no, text: Arc::from(text), severity, flags }
    }

    pub fn from_str(line_no: usize, text: &str) -> Self {
        let (severity, flags) = classify_log_line(text);
        Self { line_no, text: Arc::from(text), severity, flags }
    }

    /// `search_lower` must already be ASCII-lowercased. Allocates nothing.
    pub fn matches(&self, filter: LogFilter, search_lower: &str) -> bool {
        self.flags.matches(filter) && contains_ignore_ascii_case(&self.text, search_lower)
    }
}

/// `hay` contains `needle_lower` (already ASCII-lowercase), ignoring ASCII case, without
/// allocating a lowercased copy of `hay` (the old per-line `to_ascii_lowercase()` cost one
/// allocation per log line per frame).
pub fn contains_ignore_ascii_case(hay: &str, needle_lower: &str) -> bool {
    let n = needle_lower.as_bytes();
    if n.is_empty() {
        return true;
    }
    let h = hay.as_bytes();
    if n.len() > h.len() {
        return false;
    }
    let first = n[0];
    let last_start = h.len() - n.len();
    let mut i = 0;
    while i <= last_start {
        if h[i].to_ascii_lowercase() == first
            && h[i + 1..i + n.len()].iter().zip(&n[1..]).all(|(a, b)| a.to_ascii_lowercase() == *b)
        {
            return true;
        }
        i += 1;
    }
    false
}

/// Number of filter chips ([`LogFilter::ALL_CHIPS`]).
pub const CHIP_COUNT: usize = 7;

/// The log viewport's filtered rows and per-chip counts, kept up to date as lines arrive
/// instead of being recomputed from every entry on every frame.
///
/// `indices` stores monotonic positions (`base_idx + offset_in_entries`) of the lines that pass
/// the active filter and search. Appends are folded in incrementally ([`Self::append`]), dropping
/// the oldest lines of a capped live buffer advances `base_idx` and pops expired front entries in
/// O(drop_n) without shifting or rewriting surviving indices ([`Self::drop_front`]), and only a
/// filter or search change rebuilds from scratch ([`Self::rebuild`]).
#[derive(Debug, Clone)]
pub struct LogView {
    pub indices: VecDeque<usize>,
    pub base_idx: usize,
    pub counts: [usize; CHIP_COUNT],
    filter: LogFilter,
    query_lower: String,
}

impl Default for LogView {
    fn default() -> Self {
        Self {
            indices: VecDeque::new(),
            base_idx: 0,
            counts: [0; CHIP_COUNT],
            filter: LogFilter::All,
            query_lower: String::new(),
        }
    }
}

impl LogView {
    pub fn filter(&self) -> LogFilter {
        self.filter
    }

    pub fn query_lower(&self) -> &str {
        &self.query_lower
    }

    /// True when `filter` and `query` (raw, any case) are what the view was built for.
    pub fn is_for(&self, filter: LogFilter, query: &str) -> bool {
        self.filter == filter && self.query_lower.len() == query.len() && self.query_lower.eq_ignore_ascii_case(query)
    }

    /// Map a visible row index into the current position inside the entry buffer.
    #[inline]
    pub fn entry_index(&self, row: usize) -> Option<usize> {
        self.indices.get(row).map(|&raw| raw - self.base_idx)
    }

    /// Iterate over current entry-buffer positions of all visible rows.
    pub fn entry_indices(&self) -> impl Iterator<Item = usize> + '_ {
        let base = self.base_idx;
        self.indices.iter().map(move |&raw| raw - base)
    }

    fn count(&mut self, e: &LogEntry, add: bool) {
        let f = &e.flags;
        let hits = [true, f.error_fault, f.gpu_metal, f.display_kms, f.cpu_perf, f.non_pac, f.touch_input];
        for (c, hit) in self.counts.iter_mut().zip(hits) {
            if hit {
                if add {
                    *c += 1;
                } else {
                    *c = c.saturating_sub(1);
                }
            }
        }
    }

    pub fn rebuild(&mut self, entries: &[LogEntry], filter: LogFilter, query: &str) {
        self.filter = filter;
        self.query_lower = query.to_ascii_lowercase();
        self.indices.clear();
        self.base_idx = 0;
        self.counts = [0; CHIP_COUNT];
        self.append(entries, 0);
    }

    pub fn rebuild_deque(&mut self, entries: &VecDeque<LogEntry>, filter: LogFilter, query: &str) {
        self.filter = filter;
        self.query_lower = query.to_ascii_lowercase();
        self.indices.clear();
        self.base_idx = 0;
        self.counts = [0; CHIP_COUNT];
        self.append_deque(entries, 0);
    }

    /// Fold in `entries[start..]`, just appended to the buffer.
    pub fn append(&mut self, entries: &[LogEntry], start: usize) {
        for (i, e) in entries.iter().enumerate().skip(start) {
            self.count(e, true);
            if e.matches(self.filter, &self.query_lower) {
                self.indices.push_back(self.base_idx + i);
            }
        }
    }

    /// Fold in `entries[start..]` from a `VecDeque`, just appended to the buffer.
    pub fn append_deque(&mut self, entries: &VecDeque<LogEntry>, start: usize) {
        for (i, e) in entries.iter().enumerate().skip(start) {
            self.count(e, true);
            if e.matches(self.filter, &self.query_lower) {
                self.indices.push_back(self.base_idx + i);
            }
        }
    }

    /// Account for `dropped`, the oldest lines, about to be drained from the buffer's front.
    pub fn drop_front(&mut self, dropped: &[LogEntry]) {
        self.drop_front_iter(dropped.iter());
    }

    /// Account for `dropped` oldest lines from any iterator, in O(drop_n) without shifting surviving indices.
    pub fn drop_front_iter<'a>(&mut self, dropped: impl IntoIterator<Item = &'a LogEntry>) {
        let mut n = 0usize;
        for e in dropped {
            self.count(e, false);
            n += 1;
        }
        self.base_idx += n;
        while self.indices.front().is_some_and(|&raw| raw < self.base_idx) {
            self.indices.pop_front();
        }
    }

    pub fn clear(&mut self) {
        self.indices.clear();
        self.base_idx = 0;
        self.counts = [0; CHIP_COUNT];
    }
}

/// A log file read and classified off the UI thread.
pub struct LoadedLog {
    pub path: PathBuf,
    pub entries: Vec<LogEntry>,
    pub total_lines: usize,
}

/// Read and classify the last `max_lines` lines of `path`. Runs on a worker thread.
/// Streams the file in 256 KiB chunks tracking only a ring of tail line offsets, then reads
/// and parses only the final `max_lines` lines so multi-hundred-MB logs never sit whole in RAM.
pub fn load_log_file(path: PathBuf, max_lines: usize) -> Result<LoadedLog, String> {
    let mut file = File::open(&path).map_err(|e| format!("Could not read {}: {e}", path.display()))?;
    let mut chunk = vec![0u8; 256 * 1024];
    let mut ring = if max_lines > 0 { vec![0u64; max_lines] } else { Vec::new() };
    let mut total_lines = 0usize;
    let mut at_line_start = true;
    let mut file_pos = 0u64;

    loop {
        let n = file.read(&mut chunk).map_err(|e| format!("Could not read {}: {e}", path.display()))?;
        if n == 0 {
            break;
        }
        let slice = &chunk[..n];
        let mut i = 0usize;
        while i < n {
            if at_line_start {
                if max_lines > 0 {
                    ring[total_lines % max_lines] = file_pos + i as u64;
                }
                total_lines += 1;
                at_line_start = false;
            }
            match slice[i..].iter().position(|&b| b == b'\n') {
                Some(rel) => {
                    i += rel + 1;
                    at_line_start = true;
                }
                None => break,
            }
        }
        file_pos += n as u64;
    }

    if total_lines == 0 || max_lines == 0 {
        return Ok(LoadedLog { path, entries: Vec::new(), total_lines });
    }

    let start = total_lines.saturating_sub(max_lines);
    let keep = total_lines - start;
    let tail_offset = ring[start % max_lines];
    file.seek(SeekFrom::Start(tail_offset)).map_err(|e| format!("Could not seek {}: {e}", path.display()))?;

    let mut reader = BufReader::with_capacity(256 * 1024, file);
    let mut line_buf = Vec::with_capacity(512);
    let mut entries = Vec::with_capacity(keep);
    for i in 0..keep {
        line_buf.clear();
        let n =
            reader.read_until(b'\n', &mut line_buf).map_err(|e| format!("Could not read {}: {e}", path.display()))?;
        if n == 0 {
            break;
        }
        if line_buf.last() == Some(&b'\n') {
            line_buf.pop();
            if line_buf.last() == Some(&b'\r') {
                line_buf.pop();
            }
        }
        let text = String::from_utf8_lossy(&line_buf);
        entries.push(LogEntry::from_str(start + i + 1, &text));
    }

    Ok(LoadedLog { path, entries, total_lines })
}

const BIT_ERROR: u8 = 1 << 0;
const BIT_WARN: u8 = 1 << 1;
const BIT_GPU: u8 = 1 << 2;
const BIT_DISPLAY: u8 = 1 << 3;
const BIT_CPU: u8 = 1 << 4;
const BIT_NON_PAC: u8 = 1 << 5;
const BIT_TOUCH: u8 = 1 << 6;

const CLASSIFY_PATTERNS: &[(&str, u8)] = &[
    // Error
    ("panic(", BIT_ERROR),
    ("anic(cpu", BIT_ERROR),
    ("xnuhost e", BIT_ERROR),
    ("sigill", BIT_ERROR | BIT_NON_PAC),
    ("sigsegv", BIT_ERROR),
    ("sigbus", BIT_ERROR),
    ("sigabrt", BIT_ERROR),
    ("fatal", BIT_ERROR),
    ("error:", BIT_ERROR),
    (" error ", BIT_ERROR),
    ("[err]", BIT_ERROR),
    ("fault", BIT_ERROR),
    ("crash", BIT_ERROR),
    ("watchdog", BIT_ERROR),
    ("jetsam", BIT_ERROR),
    ("failed", BIT_ERROR),
    ("abort", BIT_ERROR),
    // Warning
    ("warn", BIT_WARN),
    ("timeout", BIT_WARN),
    ("hang detected", BIT_WARN),
    ("refused", BIT_WARN),
    ("short of memory", BIT_WARN),
    // GPU / Metal
    ("gpu", BIT_GPU),
    ("metal", BIT_GPU),
    ("vulkan", BIT_GPU),
    ("agx", BIT_GPU),
    ("kgsl", BIT_GPU),
    ("drm2kgsl", BIT_GPU),
    ("shader", BIT_GPU),
    ("spirv", BIT_GPU),
    // Display / KMS
    ("display", BIT_DISPLAY),
    ("frame:", BIT_DISPLAY),
    ("kms", BIT_DISPLAY),
    ("/dev/dri", BIT_DISPLAY),
    ("drm", BIT_DISPLAY),
    ("surfaceflinger", BIT_DISPLAY),
    ("hwc", BIT_DISPLAY),
    ("backlight", BIT_DISPLAY),
    ("vsync", BIT_DISPLAY),
    ("iosurface", BIT_DISPLAY),
    // CPU / Perf
    ("perf:", BIT_CPU),
    ("oneios-cpu", BIT_CPU),
    ("oneios-top", BIT_CPU),
    ("oneios-mem", BIT_CPU),
    ("oneios-disk", BIT_CPU),
    ("thermal", BIT_CPU),
    ("vcpu", BIT_CPU),
    ("cpu:", BIT_CPU),
    ("schedstat", BIT_CPU),
    // Non-PAC
    ("non-pac", BIT_NON_PAC),
    ("non_pac", BIT_NON_PAC),
    ("a64t", BIT_NON_PAC),
    ("a64-patch", BIT_NON_PAC),
    ("pac_emu", BIT_NON_PAC),
    ("pac:", BIT_NON_PAC),
    ("lse", BIT_NON_PAC),
    ("rcpc", BIT_NON_PAC),
    ("arm64e", BIT_NON_PAC),
    // Touch / Input
    ("touch", BIT_TOUCH),
    ("hid", BIT_TOUCH),
    ("pen:", BIT_TOUCH),
    ("epen", BIT_TOUCH),
    ("keyboard", BIT_TOUCH),
    ("haptic", BIT_TOUCH),
    ("input", BIT_TOUCH),
    ("backboardd", BIT_TOUCH),
];

/// Compact ASCII-case-insensitive Aho-Corasick DFA over compressed byte classes (~26 KiB, fits in L1).
struct ClassifierDfa {
    class: [u8; 256],
    stride: usize,
    trans: Vec<u16>,
    output: Vec<u8>,
}

fn classifier_dfa() -> &'static ClassifierDfa {
    static DFA: OnceLock<ClassifierDfa> = OnceLock::new();
    DFA.get_or_init(|| {
        let mut class = [0u8; 256];
        let mut next_class = 1u8;
        for &(pat, _) in CLASSIFY_PATTERNS {
            for &b in pat.as_bytes() {
                let lo = b.to_ascii_lowercase();
                if class[lo as usize] == 0 {
                    class[lo as usize] = next_class;
                    if lo.is_ascii_lowercase() {
                        class[lo.to_ascii_uppercase() as usize] = next_class;
                    }
                    next_class += 1;
                }
            }
        }
        let stride = next_class as usize;
        let mut trie: Vec<Vec<u16>> = vec![vec![0; stride]];
        let mut output: Vec<u8> = vec![0];
        for &(pat, bit) in CLASSIFY_PATTERNS {
            let mut u = 0usize;
            for &b in pat.as_bytes() {
                let c = class[b as usize] as usize;
                let next = trie[u][c] as usize;
                if next == 0 {
                    let id = trie.len() as u16;
                    trie.push(vec![0; stride]);
                    output.push(0);
                    trie[u][c] = id;
                    u = id as usize;
                } else {
                    u = next;
                }
            }
            output[u] |= bit;
        }
        let n_states = trie.len();
        let mut fail = vec![0usize; n_states];
        let mut queue = VecDeque::new();
        for c in 0..stride {
            let v = trie[0][c] as usize;
            if v != 0 {
                fail[v] = 0;
                queue.push_back(v);
            }
        }
        while let Some(u) = queue.pop_front() {
            let f = fail[u];
            output[u] |= output[f];
            for c in 0..stride {
                let v = trie[u][c] as usize;
                if v != 0 {
                    fail[v] = trie[f][c] as usize;
                    queue.push_back(v);
                } else {
                    trie[u][c] = trie[f][c];
                }
            }
        }
        let mut trans = Vec::with_capacity(n_states * stride);
        for row in trie {
            trans.extend_from_slice(&row);
        }
        ClassifierDfa { class, stride, trans, output }
    })
}

/// Classify a single OneiOS/xnuhost/iOS log line by severity and subsystem tags in a single zero-alloc pass.
pub fn classify_log_line(line: &str) -> (LogSeverity, CategoryFlags) {
    let dfa = classifier_dfa();
    let stride = dfa.stride;
    let mut state = 0usize;
    let mut bits = 0u8;
    for &b in line.as_bytes() {
        let cls = dfa.class[b as usize] as usize;
        state = dfa.trans[state * stride + cls] as usize;
        bits |= dfa.output[state];
    }

    let is_error = bits & BIT_ERROR != 0;
    let is_warn = !is_error && (bits & BIT_WARN != 0);
    let flags = CategoryFlags {
        error_fault: is_error || is_warn,
        gpu_metal: bits & BIT_GPU != 0,
        display_kms: bits & BIT_DISPLAY != 0,
        cpu_perf: bits & BIT_CPU != 0,
        non_pac: bits & BIT_NON_PAC != 0,
        touch_input: bits & BIT_TOUCH != 0,
    };
    let severity = if is_error {
        LogSeverity::Error
    } else if is_warn {
        LogSeverity::Warning
    } else {
        LogSeverity::Info
    };

    (severity, flags)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionLogFile {
    pub name: String,
    pub group: String,
    pub rel_path: String,
    pub full_path: PathBuf,
    pub size_bytes: u64,
    pub modified_secs: u64,
}

impl SessionLogFile {
    pub fn human_size(&self) -> String {
        crate::runner::byte_size(self.size_bytes as f64)
    }
}

/// Discover saved session logs under `out/session-logs/` and `out/logs/`.
pub fn discover_session_logs(repo_root: &Path) -> Vec<SessionLogFile> {
    let mut results = Vec::new();
    let roots =
        [("session-logs", repo_root.join("out").join("session-logs")), ("logs", repo_root.join("out").join("logs"))];

    for (root_label, dir) in roots {
        if dir.is_dir() {
            collect_logs_recursive(repo_root, root_label, &dir, 0, &mut results);
        }
    }

    results.sort_by(|a, b| b.modified_secs.cmp(&a.modified_secs).then_with(|| a.rel_path.cmp(&b.rel_path)));
    results
}

fn collect_logs_recursive(
    repo_root: &Path,
    default_group: &str,
    dir: &Path,
    depth: usize,
    out: &mut Vec<SessionLogFile>,
) {
    if depth > 3 {
        return;
    }
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        let Ok(meta) = entry.metadata() else {
            continue;
        };
        if meta.is_dir() {
            collect_logs_recursive(repo_root, default_group, &path, depth + 1, out);
        } else if meta.is_file() && is_log_like_file(&path) {
            let name = path.file_name().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
            let group = path
                .parent()
                .and_then(|p| p.file_name())
                .map(|s| s.to_string_lossy().to_string())
                .unwrap_or_else(|| default_group.to_string());
            let rel_path = path.strip_prefix(repo_root).unwrap_or(&path).display().to_string();
            let modified_secs =
                meta.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
            out.push(SessionLogFile { name, group, rel_path, full_path: path, size_bytes: meta.len(), modified_secs });
        }
    }
}

fn is_log_like_file(path: &Path) -> bool {
    let ext = path.extension().and_then(|s| s.to_str()).map(|s| s.to_ascii_lowercase());
    matches!(ext.as_deref(), Some("log" | "txt"))
}

/// Pull a remote log file from the phone (works on root `adb` AND `su -c` phones, including
/// `chmod 600` files like `/data/local/tmp/oneios/logs/xnuhost.log`) into `out/session-logs/<date>/`.
pub fn pull_remote_log_to_session(
    repo_root: &Path,
    serial: Option<&str>,
    remote_path: &str,
) -> Result<PathBuf, String> {
    let now = chrono::Local::now();
    let date_dir = repo_root.join("out").join("session-logs").join(now.format("%Y-%m-%d").to_string());
    fs::create_dir_all(&date_dir).map_err(|e| format!("Failed to create {}: {e}", date_dir.display()))?;

    let base = remote_path.rsplit('/').next().unwrap_or("xnuhost.log").trim_end_matches(".log");
    let filename = format!("{base}-{}.log", now.format("%H%M%S"));
    let dest = date_dir.join(filename);

    let quoted = format!("'{}'", remote_path.replace('\'', "'\\''"));
    let inner = format!("cat {quoted}");
    let shell_cmd = format!("if [ \"$(id -u)\" = 0 ]; then {inner}; else su -c '{}'; fi", inner.replace('\'', "'\\''"));

    let mut cmd = Command::new("adb");
    if let Some(ser) = serial.filter(|s| !s.trim().is_empty()) {
        cmd.args(["-s", ser.trim()]);
    }
    let out = cmd
        .args(["shell", &shell_cmd])
        .output()
        .map_err(|e| format!("Failed to run adb to pull {remote_path}: {e}"))?;

    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(format!("Could not pull {remote_path}: {err}"));
    }
    if out.stdout.is_empty() {
        return Err(format!("Remote log {remote_path} was empty or unreadable."));
    }

    fs::write(&dest, &out.stdout).map_err(|e| format!("Failed to write {}: {e}", dest.display()))?;
    Ok(dest)
}

/// Save the currently buffered log lines to `out/session-logs/<date>/` so analyzers can run on them.
pub fn save_entries_snapshot(repo_root: &Path, stem: &str, entries: &[LogEntry]) -> Result<PathBuf, String> {
    if entries.is_empty() {
        return Err("No log lines in buffer to save.".to_string());
    }
    let now = chrono::Local::now();
    let date_dir = repo_root.join("out").join("session-logs").join(now.format("%Y-%m-%d").to_string());
    fs::create_dir_all(&date_dir).map_err(|e| format!("Failed to create {}: {e}", date_dir.display()))?;

    let safe_stem: String =
        stem.chars().map(|c| if c.is_ascii_alphanumeric() || c == '-' || c == '_' { c } else { '-' }).collect();
    let dest = date_dir.join(format!("{safe_stem}-{}.log", now.format("%H%M%S")));
    let mut body = String::with_capacity(entries.len() * 80);
    for e in entries {
        body.push_str(&e.text);
        body.push('\n');
    }
    fs::write(&dest, body).map_err(|e| format!("Failed to write {}: {e}", dest.display()))?;
    Ok(dest)
}

/// Inputs used to format a paste-ready Markdown bug report summary.
pub struct BugReportContext<'a> {
    pub device: Option<&'a ConnectedDevice>,
    pub log_source: &'a str,
    pub active_filter: LogFilter,
    pub search_query: &'a str,
    pub entries: &'a [LogEntry],
    pub analyzer_summary: Option<&'a str>,
}

/// Format a crisp, ready-to-paste Markdown bug report for GitHub Issues or chat.
pub fn format_bug_report(ctx: &BugReportContext<'_>) -> String {
    let mut out = String::new();
    let ts = chrono::Local::now().format("%Y-%m-%d %H:%M:%S %Z");
    out.push_str("## OneiOS Diagnostics Report\n\n");
    out.push_str(&format!("- **Generated:** {ts}\n"));
    out.push_str(&format!("- **Log Source:** `{}`\n", ctx.log_source));

    if let Some(dev) = ctx.device {
        out.push_str(&format!(
            "- **Device:** {} (`{}`) — **{}**\n",
            dev.display_name(),
            dev.serial,
            dev.platform.label()
        ));
        if !dev.soc.is_empty() {
            out.push_str(&format!("- **SoC / Hardware:** `{}`\n", dev.soc));
        }
        out.push_str(&format!(
            "- **A/B Slot:** `{}` | **Root:** {} | **xnuhost:** {}\n",
            dev.active_slot,
            dev.root_status,
            if dev.xnuhost_running { format!("running ({})", dev.xnuhost_pids) } else { "idle".to_string() }
        ));
    } else {
        out.push_str("- **Device:** No active device selected\n");
    }

    let total = ctx.entries.len();
    let errors = ctx.entries.iter().filter(|e| e.severity == LogSeverity::Error).count();
    let warns = ctx.entries.iter().filter(|e| e.severity == LogSeverity::Warning).count();
    let gpu = ctx.entries.iter().filter(|e| e.flags.gpu_metal).count();
    let display = ctx.entries.iter().filter(|e| e.flags.display_kms).count();
    let non_pac = ctx.entries.iter().filter(|e| e.flags.non_pac).count();

    out.push_str(&format!(
        "- **Log Stats:** {total} lines ({errors} errors/faults, {warns} warnings, {gpu} GPU/Metal, {display} Display/KMS, {non_pac} Non-PAC)\n"
    ));
    if ctx.active_filter != LogFilter::All || !ctx.search_query.is_empty() {
        out.push_str(&format!(
            "- **Active View Filter:** `{}` (search: `{}`)\n",
            ctx.active_filter.label(),
            ctx.search_query
        ));
    }

    if let Some(summary) = ctx.analyzer_summary.filter(|s| !s.trim().is_empty()) {
        out.push_str("\n### Analyzer Output\n\n```text\n");
        let lines: Vec<&str> = summary.lines().take(60).collect();
        out.push_str(&lines.join("\n"));
        out.push_str("\n```\n");
    }

    let mut highlight: Vec<&LogEntry> = ctx.entries.iter().filter(|e| e.severity == LogSeverity::Error).collect();
    let section_title = if !highlight.is_empty() {
        if highlight.len() > 40 {
            highlight = highlight.split_off(highlight.len() - 40);
        }
        "Key Errors & Faults (up to last 40)"
    } else {
        let search_lower = ctx.search_query.to_ascii_lowercase();
        highlight = ctx.entries.iter().filter(|e| e.matches(ctx.active_filter, &search_lower)).collect();
        if highlight.len() > 40 {
            highlight = highlight.split_off(highlight.len() - 40);
        }
        "Relevant Log Excerpt (up to last 40)"
    };

    out.push_str(&format!("\n### {section_title}\n\n```text\n"));
    for e in highlight {
        out.push_str(&format!("{:>6} | {}\n", e.line_no, e.text));
    }
    out.push_str("```\n");
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn classifies_subsystems_and_severities() {
        let (sev, flags) = classify_log_line("[12.34] xnuhost E non-pac: SIGILL at 0x18001234 (LSE)");
        assert_eq!(sev, LogSeverity::Error);
        assert!(flags.error_fault);
        assert!(flags.non_pac);

        let (sev2, flags2) = classify_log_line("[45.10] metal2vulkan: Vulkan device ready (KGSL)");
        assert_eq!(sev2, LogSeverity::Info);
        assert!(flags2.gpu_metal);

        let (_, flags3) = classify_log_line("[88.01] frame: 60.0 fps /dev/dri/card0 KMS scanout");
        assert!(flags3.display_kms);

        let (_, flags4) = classify_log_line("[90.00] perf: oneios-cpu vcpu0 18% thermal=37C");
        assert!(flags4.cpu_perf);

        let (_, flags5) = classify_log_line("[91.00] touch: HID finger down pen: hover");
        assert!(flags5.touch_input);
    }

    #[test]
    fn discovers_nested_session_logs() {
        let tmp = tempfile::tempdir().unwrap();
        let d1 = tmp.path().join("out").join("session-logs").join("2026-11-30-test");
        fs::create_dir_all(&d1).unwrap();
        fs::write(d1.join("xnuhost.log"), "hello\n").unwrap();
        fs::write(d1.join("archive.zip"), "binary\n").unwrap();

        let logs = discover_session_logs(tmp.path());
        assert_eq!(logs.len(), 1);
        assert_eq!(logs[0].name, "xnuhost.log");
        assert_eq!(logs[0].group, "2026-11-30-test");
    }

    #[test]
    fn saves_snapshot_to_session_logs() {
        let tmp = tempfile::tempdir().unwrap();
        let entries = vec![LogEntry::parse(1, "[1.0] xnuhost boot"), LogEntry::parse(2, "[2.0] frame: 1")];
        let path = save_entries_snapshot(tmp.path(), "live-xnuhost", &entries).unwrap();
        assert!(path.is_file());
        let saved = fs::read_to_string(&path).unwrap();
        assert!(saved.contains("[1.0] xnuhost boot"));
        assert!(saved.contains("[2.0] frame: 1"));
    }

    #[test]
    fn formats_markdown_bug_report() {
        let entries = vec![
            LogEntry::parse(1, "[1.0] versions: runtime=v0.1.50"),
            LogEntry::parse(2, "[2.0] panic(cpu 0 caller 0xffff): test fault"),
        ];
        let report = format_bug_report(&BugReportContext {
            device: None,
            log_source: "out/session-logs/test/xnuhost.log",
            active_filter: LogFilter::All,
            search_query: "",
            entries: &entries,
            analyzer_summary: Some("boot stages: ok"),
        });
        assert!(report.contains("## OneiOS Diagnostics Report"));
        assert!(report.contains("1 errors/faults"));
        assert!(report.contains("panic(cpu 0 caller 0xffff)"));
        assert!(report.contains("boot stages: ok"));
    }
}

#[cfg(test)]
mod view_tests {
    use super::*;

    fn buf(lines: &[&str]) -> Vec<LogEntry> {
        lines.iter().enumerate().map(|(i, l)| LogEntry::parse(i + 1, *l)).collect()
    }

    #[test]
    fn case_insensitive_contains_without_alloc() {
        assert!(contains_ignore_ascii_case("Metal2Vulkan READY", "vulkan ready"));
        assert!(contains_ignore_ascii_case("abc", ""));
        assert!(!contains_ignore_ascii_case("ab", "abc"));
        assert!(!contains_ignore_ascii_case("frame: 60", "fps"));
        assert!(contains_ignore_ascii_case("xxFPS", "fps"));
    }

    #[test]
    fn incremental_view_matches_full_rebuild() {
        let mut entries = buf(&[
            "[1] boot",
            "[2] metal2vulkan: gpu ready",
            "[3] panic(cpu 0): fault",
            "[4] frame: 60 KMS",
            "[5] GPU hang detected",
        ]);
        let mut view = LogView::default();
        view.rebuild(&entries[..2], LogFilter::GpuMetal, "");
        view.append(&entries, 2);
        let mut full = LogView::default();
        full.rebuild(&entries, LogFilter::GpuMetal, "");
        assert_eq!(view.entry_indices().collect::<Vec<_>>(), full.entry_indices().collect::<Vec<_>>());
        assert_eq!(view.counts, full.counts);
        assert_eq!(view.entry_indices().collect::<Vec<_>>(), vec![1, 4]);
        assert_eq!(view.counts[0], 5);

        // Drop the two oldest lines the way a capped live buffer does.
        view.drop_front(&entries[..2]);
        entries.drain(..2);
        full.rebuild(&entries, LogFilter::GpuMetal, "");
        assert_eq!(view.entry_indices().collect::<Vec<_>>(), full.entry_indices().collect::<Vec<_>>());
        assert_eq!(view.counts, full.counts);
        assert_eq!(view.entry_indices().collect::<Vec<_>>(), vec![2]);
    }

    #[test]
    fn view_tracks_query_and_filter() {
        let entries = buf(&["Touch: down", "touch: up", "frame"]);
        let mut view = LogView::default();
        view.rebuild(&entries, LogFilter::All, "TOUCH");
        assert!(view.is_for(LogFilter::All, "touch"));
        assert!(!view.is_for(LogFilter::GpuMetal, "touch"));
        assert_eq!(view.entry_indices().collect::<Vec<_>>(), vec![0, 1]);
    }

    #[test]
    fn dfa_classifier_matches_every_pattern_case_insensitively() {
        for &(pat, bit) in CLASSIFY_PATTERNS {
            for sample in [pat.to_string(), pat.to_ascii_uppercase(), format!("prefix {pat} suffix")] {
                let (sev, flags) = classify_log_line(&sample);
                if bit & BIT_ERROR != 0 {
                    assert_eq!(sev, LogSeverity::Error, "{sample}");
                    assert!(flags.error_fault, "{sample}");
                } else if bit & BIT_WARN != 0 {
                    assert_eq!(sev, LogSeverity::Warning, "{sample}");
                    assert!(flags.error_fault, "{sample}");
                }
                if bit & BIT_GPU != 0 {
                    assert!(flags.gpu_metal, "{sample}");
                }
                if bit & BIT_DISPLAY != 0 {
                    assert!(flags.display_kms, "{sample}");
                }
                if bit & BIT_CPU != 0 {
                    assert!(flags.cpu_perf, "{sample}");
                }
                if bit & BIT_NON_PAC != 0 {
                    assert!(flags.non_pac, "{sample}");
                }
                if bit & BIT_TOUCH != 0 {
                    assert!(flags.touch_input, "{sample}");
                }
            }
        }
        // Overlapping prefix patterns: "drm2kgsl" sets BOTH gpu_metal and display_kms ("drm").
        let (sev, flags) = classify_log_line("DRM2KGSL ok");
        assert_eq!(sev, LogSeverity::Info);
        assert!(flags.gpu_metal && flags.display_kms);
        // Non-ASCII UTF-8 bytes reset cleanly without crashing or false matching.
        let (sev, flags) = classify_log_line("héllo 世界 panic(cpu 0)");
        assert_eq!(sev, LogSeverity::Error);
        assert!(flags.error_fault);
    }

    #[test]
    fn loads_tail_of_log_file() {
        let tmp = tempfile::tempdir().unwrap();
        let p = tmp.path().join("x.log");
        fs::write(&p, "a\nb\nc\nd\n").unwrap();
        let loaded = load_log_file(p, 2).unwrap();
        assert_eq!(loaded.total_lines, 4);
        assert_eq!(loaded.entries.len(), 2);
        assert_eq!(loaded.entries[0].line_no, 3);
        assert_eq!(&*loaded.entries[1].text, "d");
    }

    #[test]
    #[ignore]
    fn bench_gui_log_workbench() {
        use std::fmt::Write as _;
        use std::hint::black_box;
        use std::time::Instant;

        let mixed_templates = [
            "[  100.123] xnuhost I metal2vulkan: Vulkan queue submit 14 cmdbufs (KGSL 60.0 fps, shader cache hit)\n",
            "[  100.234] xnuhost I display: frame: 60.0 fps /dev/dri/card0 KMS scanout commit in 1.2 ms\n",
            "[  100.345] xnuhost I perf: oneios-cpu vcpu0 22% vcpu1 18% thermal=38C frequency 2265 MHz\n",
            "[  100.456] xnuhost I touch: HID finger down (x=720, y=1560) pen: hover pressure=0\n",
            "[  100.567] xnuhost E non-pac: SIGILL at 0x18001234 (LSE fallback) fault recovered\n",
            "[  100.678] xnuhost I virtio: gpu#0 q0 +1200 q1 +30 input#0 q0 +5400 normal tick\n",
            "[  100.789] guest     SpringBoard[30] Default [com.apple.SpringBoard:Common] animation tick ok\n",
            "[  100.890] guest     Preferences[512] Default [com.apple.hangtracer:] Hang detected: 0.42s warning\n",
            "[  100.901] guest     backboardd[52] Default [com.apple.BackBoard:HID] delivered event batch\n",
            "[  100.999] xnuhost I memory: host MemAvailable 2400 MiB of 11084 MiB (0 MiB given back)\n",
        ];

        // 1. load_log_file(&path, 30_000) on a ~40 MB (~400,000-line) synthetic xnuhost.log.
        let tmp = tempfile::tempdir().unwrap();
        let log_path = tmp.path().join("bench-xnuhost.log");
        let target_bytes = 40 * 1024 * 1024;
        let mut big = String::with_capacity(target_bytes + 4096);
        let mut line_idx = 0usize;
        while big.len() < target_bytes {
            let tpl = mixed_templates[line_idx % mixed_templates.len()];
            let _ = write!(big, "{:06} {}", line_idx, tpl);
            line_idx += 1;
        }
        let file_mb = big.len() as f64 / (1024.0 * 1024.0);
        fs::write(&log_path, &big).unwrap();
        drop(big);

        let t0 = Instant::now();
        let loaded = black_box(load_log_file(log_path.clone(), 30_000).unwrap());
        let load_elapsed = t0.elapsed();
        let load_ms = load_elapsed.as_secs_f64() * 1000.0;
        assert_eq!(loaded.entries.len(), 30_000);
        assert_eq!(loaded.total_lines, line_idx);
        println!(
            "BENCH bench_gui_load_log_file: {:.2} ms ({:.1} MB/s, {:.1} MB, {} total lines -> 30000 kept)",
            load_ms,
            file_mb / load_elapsed.as_secs_f64(),
            file_mb,
            loaded.total_lines
        );
        drop(loaded);
        drop(tmp);

        // 2. classify_log_line over 30,000 realistic mixed lines x 5 = 150,000 classifications.
        let sample_lines: Vec<String> = (0..30_000)
            .map(|i| {
                format!("[{:8.3}] {}", 10.0 + i as f64 * 0.01, mixed_templates[i % mixed_templates.len()].trim_end())
            })
            .collect();
        const CLASSIFY_REPS: usize = 5;
        let t1 = Instant::now();
        let mut err_hits = 0usize;
        for _ in 0..CLASSIFY_REPS {
            for line in &sample_lines {
                let (sev, flags) = classify_log_line(line);
                if sev == LogSeverity::Error || flags.gpu_metal {
                    err_hits += 1;
                }
            }
        }
        black_box(err_hits);
        let classify_elapsed = t1.elapsed();
        let classify_ms = classify_elapsed.as_secs_f64() * 1000.0;
        let total_classifications = sample_lines.len() * CLASSIFY_REPS;
        println!(
            "BENCH bench_gui_classify_log_line: {:.2} ms ({:.0} lines/s, {} classifications)",
            classify_ms,
            total_classifications as f64 / classify_elapsed.as_secs_f64(),
            total_classifications
        );

        // 3. Pushing 80,000 live lines through LogView + drop_front matching append_live at 30,000 cap.
        const MAX_LIVE: usize = 30_000;
        const DROP_BLOCK: usize = 2_000;
        const TOTAL_LIVE: usize = 80_000;
        const BATCH_SIZE: usize = 200;
        let prebuilt: Vec<LogEntry> =
            (0..TOTAL_LIVE).map(|i| LogEntry::parse(i + 1, sample_lines[i % sample_lines.len()].as_str())).collect();

        let t2 = Instant::now();
        let mut entries: Vec<LogEntry> = Vec::with_capacity(MAX_LIVE + BATCH_SIZE);
        let mut view = LogView::default();
        view.rebuild(&[], LogFilter::All, "");
        for chunk in prebuilt.chunks(BATCH_SIZE) {
            let incoming = chunk.len();
            if entries.len() + incoming > MAX_LIVE {
                let excess = entries.len() + incoming - MAX_LIVE;
                let drop_n = excess.div_ceil(DROP_BLOCK).saturating_mul(DROP_BLOCK).min(entries.len());
                view.drop_front(&entries[..drop_n]);
                entries.drain(..drop_n);
            }
            let start = entries.len();
            entries.extend(chunk.iter().cloned());
            view.append(&entries, start);
        }
        let push_elapsed = t2.elapsed();
        let push_ms = push_elapsed.as_secs_f64() * 1000.0;
        black_box((&entries, &view));
        assert!(entries.len() <= MAX_LIVE);
        assert_eq!(view.counts[0], entries.len());
        assert_eq!(view.indices.len(), entries.len());
        println!(
            "BENCH bench_gui_log_view_live_push: {:.2} ms ({:.0} lines/s, {} lines pushed, {} retained)",
            push_ms,
            TOTAL_LIVE as f64 / push_elapsed.as_secs_f64(),
            TOTAL_LIVE,
            entries.len()
        );
    }
}
