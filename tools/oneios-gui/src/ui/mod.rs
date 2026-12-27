//! OneiOS Studio's state, the messages its worker threads send, and the actions its views call.
//!
//! The UI thread never blocks: device scans, file reads and writes, log pulls and every command
//! run on worker threads, which send a [`Msg`] and wake the window; [`poll`] drains them once a
//! frame, so a burst of 1,000 streamed lines is one state change and one commit. Live log lines
//! are classified on their forwarder thread, and the filtered view of the log buffer
//! ([`LogView`]) is updated as lines arrive, never recomputed by a view.

pub mod build;
pub mod console;
pub mod home;
pub mod logs;
pub mod pal;
pub mod samsung;
pub mod shell;
pub mod treble;
pub mod widgets;

use std::collections::{BTreeSet, HashMap, VecDeque};
use std::path::PathBuf;
use std::sync::{OnceLock, mpsc};

use rune::{Chord, KeyEvent, TextEdit, Tx, Waker};

use crate::commands;
use crate::conf::{ConfEntry, SwitchSpec, curated_default_switches, parse_switches_json, parse_xnuhost_conf};
use crate::device::{ConnectedDevice, DeviceScanReport, scan_devices};
use crate::logs::{
    LoadedLog, LogEntry, LogFilter, LogView, SessionLogFile, discover_session_logs, load_log_file,
    pull_remote_log_to_session, save_entries_snapshot,
};
use crate::paths::RepoPaths;
use crate::runner::{BuildProgress, CancelHandle, CommandSpec, StreamEvent, run_capture, spawn_streaming};

/// The live log buffer's cap, and how many of its oldest lines go at once when it is full.
pub const MAX_LIVE_LINES: usize = 30_000;
const DROP_BLOCK: usize = 2_000;
/// A saved log opens at most its last this many lines.
pub const MAX_FILE_LINES: usize = 30_000;
/// A console keeps at most this many lines.
const MAX_CONSOLE_LINES: usize = 8_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Tab {
    Home,
    Samsung,
    Treble,
    Build,
    Logs,
}

impl Tab {
    pub const ALL: [Tab; 5] = [Tab::Home, Tab::Samsung, Tab::Treble, Tab::Build, Tab::Logs];

    pub fn title(self) -> &'static str {
        match self {
            Tab::Home => "Home",
            Tab::Samsung => "Samsung / OneOS",
            Tab::Treble => "Treble / Android One",
            Tab::Build => "Build",
            Tab::Logs => "Logs",
        }
    }

    pub fn key(self) -> &'static str {
        match self {
            Tab::Home => "1",
            Tab::Samsung => "2",
            Tab::Treble => "3",
            Tab::Build => "4",
            Tab::Logs => "5",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RunStatus {
    Idle,
    Running,
    Passed,
    Failed(Option<i32>),
    Cancelled,
}

impl RunStatus {
    pub fn label(self) -> String {
        match self {
            RunStatus::Idle => "Idle".into(),
            RunStatus::Running => "Running".into(),
            RunStatus::Passed => "Passed".into(),
            RunStatus::Failed(Some(c)) => format!("Failed ({c})"),
            RunStatus::Failed(None) => "Failed".into(),
            RunStatus::Cancelled => "Cancelled".into(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum BuildTarget {
    CompleteBuild,
    OneiosTool,
    Runtime,
    HostedKernel,
    Prelink,
    ImageSet,
    OneosApk,
    RuntimeHostTests,
    KernelHostTests,
    OneiosToolTests,
}

/// Which streaming console a line or a view belongs to.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConsoleId {
    Hub,
    Build,
    Analyzer,
}

/// A command's streamed output.
pub struct Console {
    pub title: String,
    pub preview: String,
    /// Lines with their stream (true: stderr) and a running number, so rows keep stable keys
    /// while the oldest lines are dropped.
    pub lines: VecDeque<(u64, bool, String)>,
    pub next_no: u64,
    pub status: RunStatus,
    pub progress: Option<BuildProgress>,
    pub progress_lanes: std::collections::BTreeMap<String, BuildProgress>,
    pub cancel: Option<CancelHandle>,
    /// Which run the lines belong to: a stale run's late lines are dropped.
    pub run: u64,
    /// Bumped when lines are dropped from the front, so the list rekeys once.
    pub version: u64,
}

impl Default for Console {
    fn default() -> Self {
        Console {
            title: "Console".into(),
            preview: String::new(),
            lines: VecDeque::new(),
            next_no: 1,
            status: RunStatus::Idle,
            progress: None,
            progress_lanes: std::collections::BTreeMap::new(),
            cancel: None,
            run: 0,
            version: 0,
        }
    }
}

impl Console {
    fn start(&mut self, title: String, preview: String, handle: CancelHandle) -> u64 {
        if let Some(prev) = self.cancel.take() {
            prev.cancel();
        }
        self.title = title;
        self.preview = preview;
        self.lines.clear();
        self.next_no = 1;
        self.version += 1;
        self.status = RunStatus::Running;
        self.progress = None;
        self.progress_lanes.clear();
        self.cancel = Some(handle);
        self.run += 1;
        self.run
    }

    fn push(&mut self, is_err: bool, text: String) {
        if self.lines.len() >= MAX_CONSOLE_LINES {
            self.lines.drain(..500);
            self.version += 1;
        }
        self.lines.push_back((self.next_no, is_err, text));
        self.next_no += 1;
    }

    fn finish(&mut self, code: Option<i32>, cancelled: bool) {
        self.cancel = None;
        self.status = if cancelled {
            RunStatus::Cancelled
        } else if code == Some(0) {
            RunStatus::Passed
        } else {
            RunStatus::Failed(code)
        };
    }

    pub fn text(&self) -> String {
        join(self.lines.iter().map(|(_, _, l)| l.as_str()))
    }

    pub fn clear(&mut self) {
        self.lines.clear();
        self.version += 1;
    }
}

/// A notice in the bottom-right stack (`toast/view.rs`).
pub struct Toast {
    pub id: u64,
    pub title: String,
    pub error: bool,
    /// Seconds on the app clock when it goes.
    pub until: f64,
}

/// Everything a worker thread hands back.
pub enum Msg {
    Devices(DeviceScanReport),
    SessionLogs(Vec<SessionLogFile>),
    Switches(Vec<SwitchSpec>),
    Conf(Result<(Option<i32>, String, String), String>),
    Pulled(Result<PathBuf, String>),
    Snapshot(Result<PathBuf, String>),
    Loaded { load: u64, result: Result<LoadedLog, String> },
    Console { id: ConsoleId, run: u64, events: Vec<StreamEvent> },
    LiveLines { run: u64, lines: Vec<LogEntry> },
    LiveEnd { run: u64, code: Option<i32>, cancelled: bool, error: Option<String> },
}

/// The channel workers send on, and the waker that brings the window round to [`poll`].
#[derive(Clone)]
pub struct Outbox {
    tx: mpsc::Sender<Msg>,
    waker: Option<Waker>,
}

impl Outbox {
    pub fn send(&self, m: Msg) {
        if self.tx.send(m).is_ok()
            && let Some(w) = &self.waker
        {
            w();
        }
    }

    /// Run `work` on a worker thread and send what it returns.
    pub fn spawn(&self, work: impl FnOnce() -> Msg + Send + 'static) {
        let out = self.clone();
        std::thread::spawn(move || out.send(work()));
    }
}

/// The text fields, one per input the hubs and the build table use.
pub struct Inputs {
    pub version_code: TextEdit,
    pub stage_runtime: TextEdit,
    pub stage_manifest: TextEdit,
    pub app_apk: TextEdit,
    pub conf_key: TextEdit,
    pub conf_val: TextEdit,
    pub conf_filter: TextEdit,
    pub hw_out: TextEdit,
    pub dsc_cache: TextEdit,
    pub table_out: TextEdit,
    pub cpus: TextEdit,
    pub ram: TextEdit,
    pub export_img: TextEdit,
    pub build_stage: TextEdit,
    pub hosted_out: TextEdit,
    pub prelink_kernel: TextEdit,
    pub image_profile: TextEdit,
    pub image_kc: TextEdit,
    pub log_search: TextEdit,
    pub log_path: TextEdit,
    pub ioslog_target: TextEdit,
    pub palette: TextEdit,
}

fn edit(s: &str) -> TextEdit {
    TextEdit::new(s)
}

impl Default for Inputs {
    fn default() -> Self {
        Inputs {
            version_code: edit(""),
            stage_runtime: edit("out/stage/runtime"),
            stage_manifest: edit("out/kernel/24B156"),
            app_apk: edit(""),
            conf_key: edit(""),
            conf_val: edit(""),
            conf_filter: edit(""),
            hw_out: edit("out/hw-probe"),
            dsc_cache: edit("out/ios27-cache/dyld_shared_cache_arm64e"),
            table_out: edit("out/treble/a64-patch-table.bin"),
            cpus: edit(""),
            ram: edit(""),
            export_img: edit("out/treble/oneios-gsi.img"),
            build_stage: edit("out/stage/runtime"),
            hosted_out: edit("gui-hosted"),
            prelink_kernel: edit("out/kernel/current-hosted-gui-hosted-24B156/xnu.macho"),
            image_profile: edit("profiles/ios-27.2.1-iPhone18,2.toml"),
            image_kc: edit("out/kernel/24B156-gui-prelink/kernel.kc"),
            log_search: edit(""),
            log_path: edit(""),
            ioslog_target: edit("out/pulled-ioslog"),
            palette: edit(""),
        }
    }
}

/// The log workbench: the buffer, its cached filtered view, the source and the selection.
pub struct LogState {
    pub entries: VecDeque<LogEntry>,
    pub view: LogView,
    pub filter: LogFilter,
    /// Bumped whenever the shown rows are replaced or reordered (not on appends), so the
    /// virtual list rekeys only then.
    pub version: u64,
    pub follow: bool,
    pub source: String,
    pub file: Option<PathBuf>,
    pub remote: Option<String>,
    pub live_kind: String,
    /// The live stream's run and cancel handle.
    pub live: Option<(u64, CancelHandle)>,
    pub live_run: u64,
    pub load: u64,
    pub loading: bool,
    pub pulling: bool,
    pub selected: BTreeSet<usize>,
    pub anchor: Option<usize>,
    pub show_analyzer: bool,
    pub show_ioslog: bool,
}

impl Default for LogState {
    fn default() -> Self {
        LogState {
            entries: VecDeque::new(),
            view: LogView::default(),
            filter: LogFilter::All,
            version: 0,
            follow: true,
            source: "No log open".into(),
            file: None,
            remote: None,
            live_kind: "xnuhost".into(),
            live: None,
            live_run: 0,
            load: 0,
            loading: false,
            pulling: false,
            selected: BTreeSet::new(),
            anchor: None,
            show_analyzer: false,
            show_ioslog: false,
        }
    }
}

pub struct Studio {
    pub paths: RepoPaths,
    pub tab: Tab,
    /// None follows the system appearance; Some forces dark or light.
    pub dark: Option<bool>,
    /// The system appearance the last view saw (rows built later by a virtual list read it).
    pub system_dark: std::cell::Cell<bool>,
    pub sidebar_open: bool,
    pub drawer_open: bool,
    pub drawer_build: bool,
    pub palette_open: bool,
    pub palette_sel: usize,
    pub scanning: bool,
    pub scan: DeviceScanReport,
    pub selected_serial: Option<String>,
    pub toasts: Vec<Toast>,
    next_toast: u64,
    pub clock: f64,
    pub hub: Console,
    pub build: Console,
    pub analyzer: Console,
    pub inputs: Inputs,
    pub conf_entries: Vec<ConfEntry>,
    pub conf_loaded: bool,
    pub switches: Vec<SwitchSpec>,
    pub gsi_armed: bool,
    pub gsi_reboot: bool,
    pub build_status: HashMap<BuildTarget, RunStatus>,
    pub active_build: Option<BuildTarget>,
    pub logs: LogState,
    pub session_logs: Vec<SessionLogFile>,
    scanning_logs: bool,
    inbox: mpsc::Receiver<Msg>,
    out: Outbox,
}

/// The app's initial state (`AppSpec::init`).
pub fn init() -> Studio {
    let (tx, rx) = mpsc::channel();
    Studio {
        paths: RepoPaths::discover(),
        tab: Tab::Home,
        dark: None,
        system_dark: std::cell::Cell::new(true),
        sidebar_open: true,
        drawer_open: false,
        drawer_build: false,
        palette_open: false,
        palette_sel: 0,
        scanning: false,
        scan: DeviceScanReport::default(),
        selected_serial: None,
        toasts: Vec::new(),
        next_toast: 0,
        clock: 0.0,
        hub: Console::default(),
        build: Console::default(),
        analyzer: Console::default(),
        inputs: Inputs::default(),
        conf_entries: Vec::new(),
        conf_loaded: false,
        switches: curated_default_switches(),
        gsi_armed: false,
        gsi_reboot: false,
        build_status: HashMap::new(),
        active_build: None,
        logs: LogState::default(),
        session_logs: Vec::new(),
        scanning_logs: false,
        inbox: rx,
        out: Outbox { tx, waker: None },
    }
}

/// `AppSpec::setup`: keep the waker, then start the first scans.
pub fn setup(s: &mut Studio, waker: Waker) {
    s.out.waker = Some(waker);
    s.refresh_session_logs();
    s.refresh_devices();
    s.load_switch_catalog();
}

/// `AppSpec::poll`: drain what the workers sent, sync the log view with the search field, and
/// expire toasts. Returns whether anything changed.
pub fn poll(s: &mut Studio, clock: f64, tx: &mut Tx) -> bool {
    s.clock = clock;
    let mut changed = false;
    while let Ok(m) = s.inbox.try_recv() {
        changed = true;
        s.apply(m);
    }
    if s.sync_log_view() {
        changed = true;
    }
    let before = s.toasts.len();
    s.toasts.retain(|t| t.until > clock);
    if s.toasts.len() != before {
        changed = true;
    }
    if let Some(next) = s.toasts.iter().map(|t| t.until).reduce(f64::min) {
        tx.wake_after(std::time::Duration::from_secs_f64((next - clock).max(0.05)));
    }
    changed
}

/// The app's shortcuts. `mod` is Ctrl on Linux and Windows, Cmd on macOS.
pub const SHORTCUTS: &[(&str, Shortcut)] = &[
    ("mod+1", Shortcut::Tab(Tab::Home)),
    ("mod+2", Shortcut::Tab(Tab::Samsung)),
    ("mod+3", Shortcut::Tab(Tab::Treble)),
    ("mod+4", Shortcut::Tab(Tab::Build)),
    ("mod+5", Shortcut::Tab(Tab::Logs)),
    ("mod+k", Shortcut::Palette),
    ("mod+b", Shortcut::Sidebar),
    ("mod+j", Shortcut::Console),
    ("mod+r", Shortcut::Rescan),
    ("mod+shift+t", Shortcut::Theme),
    ("escape", Shortcut::Escape),
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Shortcut {
    Tab(Tab),
    Palette,
    Sidebar,
    Console,
    Rescan,
    Theme,
    Escape,
}

fn parsed_shortcuts() -> &'static [(Chord, Shortcut)] {
    static PARSED: OnceLock<Vec<(Chord, Shortcut)>> = OnceLock::new();
    PARSED.get_or_init(|| {
        SHORTCUTS.iter().filter_map(|(chord, action)| Chord::parse(chord).ok().map(|c| (c, *action))).collect()
    })
}

/// `AppSpec::on_key`: the shortcuts, then the palette's arrows and Enter.
pub fn on_key(s: &mut Studio, ev: &KeyEvent, tx: &mut Tx) -> bool {
    if s.palette_open {
        match ev.key {
            rune::Key::Down => {
                s.palette_sel = s.palette_sel.saturating_add(1);
                return true;
            }
            rune::Key::Up => {
                s.palette_sel = s.palette_sel.saturating_sub(1);
                return true;
            }
            rune::Key::Enter => {
                shell::run_palette_selection(s, tx);
                return true;
            }
            _ => {}
        }
    }
    for (c, action) in parsed_shortcuts() {
        if c.matches_tx(ev, tx) {
            s.shortcut(*action, tx);
            return true;
        }
    }
    false
}

fn join<'a>(lines: impl Iterator<Item = &'a str>) -> String {
    let mut out = String::new();
    for (i, l) in lines.enumerate() {
        if i > 0 {
            out.push('\n');
        }
        out.push_str(l);
    }
    out
}

impl Studio {
    pub fn is_dark(&self, system_dark: bool) -> bool {
        self.dark.unwrap_or(system_dark)
    }

    /// The palette for the appearance the window shows.
    pub fn pal(&self) -> &'static pal::Pal {
        pal::pal(self.dark.unwrap_or(self.system_dark.get()))
    }

    pub fn shortcut(&mut self, action: Shortcut, tx: &mut Tx) {
        match action {
            Shortcut::Tab(t) => self.tab = t,
            Shortcut::Palette => {
                self.palette_open = !self.palette_open;
                self.inputs.palette = TextEdit::new("");
                self.palette_sel = 0;
                if self.palette_open {
                    tx.focus("palette-input", false);
                }
            }
            Shortcut::Sidebar => self.sidebar_open = !self.sidebar_open,
            Shortcut::Console => self.drawer_open = !self.drawer_open,
            Shortcut::Rescan => self.refresh_devices(),
            Shortcut::Theme => {
                let now = self.dark.unwrap_or(true);
                self.dark = Some(!now);
            }
            Shortcut::Escape => self.palette_open = false,
        }
    }

    pub fn toast(&mut self, title: impl Into<String>, error: bool) {
        self.next_toast += 1;
        self.toasts.push(Toast {
            id: self.next_toast,
            title: title.into(),
            error,
            until: self.clock + if error { 8.0 } else { 4.0 },
        });
        if self.toasts.len() > 4 {
            self.toasts.remove(0);
        }
    }

    pub fn dismiss_toast(&mut self, id: u64) {
        self.toasts.retain(|t| t.id != id);
    }

    pub fn active_device(&self) -> Option<&ConnectedDevice> {
        if let Some(sel) = &self.selected_serial
            && let Some(d) = self.scan.devices.iter().find(|d| &d.serial == sel)
        {
            return Some(d);
        }
        self.scan.devices.first()
    }

    pub fn serial(&self) -> Option<String> {
        self.active_device().map(|d| d.serial.clone())
    }

    pub fn console(&self, id: ConsoleId) -> &Console {
        match id {
            ConsoleId::Hub => &self.hub,
            ConsoleId::Build => &self.build,
            ConsoleId::Analyzer => &self.analyzer,
        }
    }

    fn console_mut(&mut self, id: ConsoleId) -> &mut Console {
        match id {
            ConsoleId::Hub => &mut self.hub,
            ConsoleId::Build => &mut self.build,
            ConsoleId::Analyzer => &mut self.analyzer,
        }
    }

    // ---- Messages ---------------------------------------------------------------------------

    /// Fold one worker message into state. Returns true when live log lines were appended.
    fn apply(&mut self, m: Msg) -> bool {
        match m {
            Msg::Devices(report) => {
                self.scanning = false;
                let keep = self
                    .selected_serial
                    .as_ref()
                    .filter(|sel| report.devices.iter().any(|d| &d.serial == *sel))
                    .cloned();
                self.selected_serial = keep.or_else(|| report.devices.first().map(|d| d.serial.clone()));
                let count = report.devices.len();
                self.scan = report;
                match self.active_device() {
                    None => self.toast("No ADB or Fastboot device connected", false),
                    Some(d) => {
                        let msg = format!("{} · {}", d.display_name(), d.platform.label());
                        self.toast(if count > 1 { format!("{count} devices · {msg}") } else { msg }, false)
                    }
                }
            }
            Msg::SessionLogs(logs) => {
                self.scanning_logs = false;
                self.session_logs = logs;
            }
            Msg::Switches(sw) => {
                if !sw.is_empty() {
                    self.switches = sw;
                }
            }
            Msg::Conf(res) => match res {
                Ok((Some(0), out, _)) => {
                    self.conf_entries = parse_xnuhost_conf(&out);
                    self.conf_loaded = true;
                    self.toast(format!("Loaded {} xnuhost.conf override(s)", self.conf_entries.len()), false);
                }
                Ok((code, out, err)) => {
                    let detail = if err.trim().is_empty() { out } else { err };
                    self.toast(
                        format!("phone conf show exited {code:?}: {}", detail.lines().next().unwrap_or("error")),
                        true,
                    );
                }
                Err(e) => self.toast(e, true),
            },
            Msg::Pulled(res) => {
                self.logs.pulling = false;
                match res {
                    Ok(dest) => {
                        self.refresh_session_logs();
                        self.tab = Tab::Logs;
                        self.open_log_file(dest);
                    }
                    Err(e) => self.toast(e, true),
                }
            }
            Msg::Snapshot(res) => match res {
                Ok(dest) => {
                    self.refresh_session_logs();
                    let rel = dest.strip_prefix(&self.paths.root).unwrap_or(&dest).display().to_string();
                    self.logs.file = Some(dest);
                    self.toast(format!("Saved snapshot to {rel}: analyzers ready"), false);
                }
                Err(e) => self.toast(e, true),
            },
            Msg::Loaded { load, result } => {
                if load != self.logs.load {
                    return false;
                }
                self.logs.loading = false;
                match result {
                    Ok(loaded) => {
                        let display = self.rel(&loaded.path);
                        let (shown, total) = (loaded.entries.len(), loaded.total_lines);
                        self.replace_log_entries(loaded.entries);
                        self.logs.file = Some(loaded.path);
                        self.logs.remote = None;
                        self.logs.source = if shown < total {
                            format!("{display} (last {shown} of {total} lines)")
                        } else {
                            display.clone()
                        };
                        self.toast(format!("Opened {display} ({total} lines)"), false);
                        return true;
                    }
                    Err(e) => self.toast(e, true),
                }
            }
            Msg::Console { id, run, events } => {
                if self.console(id).run != run {
                    return false;
                }
                for ev in events {
                    self.console_event(id, ev);
                }
            }
            Msg::LiveLines { run, lines } => {
                if self.logs.live.as_ref().map(|(r, _)| *r) != Some(run) {
                    return false;
                }
                self.append_live(lines);
                return true;
            }
            Msg::LiveEnd { run, code, cancelled, error } => {
                if self.logs.live.as_ref().map(|(r, _)| *r) == Some(run) {
                    self.logs.live = None;
                    match error {
                        Some(e) => self.toast(e, true),
                        None if !cancelled => {
                            self.toast(format!("Live log stream ended (exit {code:?})"), code != Some(0))
                        }
                        None => {}
                    }
                }
            }
        }
        false
    }

    fn console_event(&mut self, id: ConsoleId, ev: StreamEvent) {
        match ev {
            StreamEvent::Line { is_stderr, text } => {
                let c = self.console_mut(id);
                if id == ConsoleId::Build
                    && let Some(progress) = BuildProgress::parse(&text)
                {
                    let lane = progress
                        .phase()
                        .and_then(|phase| phase.split_once(": ").map(|(lane, _)| lane))
                        .filter(|lane| !lane.is_empty())
                        .unwrap_or("build")
                        .to_owned();
                    c.progress_lanes.insert(lane, progress.clone());
                    c.progress = Some(progress);
                } else {
                    c.push(is_stderr, text);
                }
            }
            StreamEvent::Exited { code, cancelled } => {
                let c = self.console_mut(id);
                c.finish(code, cancelled);
                let (title, status) = (c.title.clone(), c.status);
                if id == ConsoleId::Build
                    && let Some(target) = self.active_build
                {
                    self.build_status.insert(target, status);
                    if target == BuildTarget::OneiosTool && status == RunStatus::Passed {
                        self.paths = RepoPaths::from_root(self.paths.root.clone());
                        self.load_switch_catalog();
                    }
                }
                self.toast(format!("{title}: {}", status.label()), matches!(status, RunStatus::Failed(_)));
            }
            StreamEvent::Error(err) => {
                let c = self.console_mut(id);
                c.push(true, err.clone());
                c.finish(None, false);
                if id == ConsoleId::Build
                    && let Some(target) = self.active_build
                {
                    self.build_status.insert(target, RunStatus::Failed(None));
                }
                self.toast(err, true);
            }
        }
    }

    // ---- Scans ------------------------------------------------------------------------------

    pub fn refresh_devices(&mut self) {
        if self.scanning {
            return;
        }
        self.scanning = true;
        self.refresh_session_logs();
        let paths = self.paths.clone();
        self.out.spawn(move || Msg::Devices(scan_devices(&paths)));
    }

    /// Re-index `out/session-logs/` and `out/logs/` on a worker thread.
    pub fn refresh_session_logs(&mut self) {
        if self.scanning_logs {
            return;
        }
        self.scanning_logs = true;
        let root = self.paths.root.clone();
        self.out.spawn(move || Msg::SessionLogs(discover_session_logs(&root)));
    }

    pub fn load_switch_catalog(&mut self) {
        if !self.paths.oneios_tool.is_compiled() {
            return;
        }
        let spec = commands::switches_json(&self.paths);
        self.out.spawn(move || {
            Msg::Switches(match run_capture(&spec) {
                Ok((Some(0), out, _)) => parse_switches_json(&out),
                _ => Vec::new(),
            })
        });
    }

    pub fn refresh_phone_conf(&mut self) {
        let spec = commands::phone_conf_show(&self.paths, self.serial().as_deref());
        self.toast("Loading xnuhost.conf from the phone...", false);
        self.out.spawn(move || Msg::Conf(run_capture(&spec)));
    }

    // ---- Commands ---------------------------------------------------------------------------

    /// Stream `spec` into console `id`; one forwarder thread batches its events.
    fn run_in(&mut self, id: ConsoleId, spec: CommandSpec) -> bool {
        let preview = spec.preview_command();
        let label = spec.display_label.clone();
        match spawn_streaming(spec) {
            Ok((handle, rx)) => {
                let run = self.console_mut(id).start(label.clone(), preview, handle);
                let out = self.out.clone();
                std::thread::spawn(move || {
                    while let Ok(first) = rx.recv_blocking() {
                        let mut events = vec![first];
                        while events.len() < 1024 {
                            match rx.try_recv() {
                                Ok(ev) => events.push(ev),
                                Err(_) => break,
                            }
                        }
                        out.send(Msg::Console { id, run, events });
                    }
                });
                self.toast(format!("Running {label}"), false);
                true
            }
            Err(e) => {
                let c = self.console_mut(id);
                c.push(true, e.clone());
                c.status = RunStatus::Failed(None);
                self.toast(e, true);
                false
            }
        }
    }

    /// A phone or hub command, into the drawer's hub console.
    pub fn run_hub(&mut self, spec: CommandSpec) {
        self.drawer_open = true;
        self.drawer_build = false;
        self.run_in(ConsoleId::Hub, spec);
    }

    /// A hub command that may fail to build its spec (a bad path or name).
    pub fn run_hub_res(&mut self, spec: Result<CommandSpec, String>) {
        match spec {
            Ok(spec) => self.run_hub(spec),
            Err(e) => self.toast(e, true),
        }
    }

    pub fn run_build(&mut self, target: BuildTarget, spec: Result<CommandSpec, String>) {
        let spec = match spec {
            Ok(s) => s,
            Err(e) => {
                self.build_status.insert(target, RunStatus::Failed(None));
                self.toast(e, true);
                return;
            }
        };
        self.drawer_open = true;
        self.drawer_build = true;
        self.active_build = Some(target);
        let ok = self.run_in(ConsoleId::Build, spec);
        self.build_status.insert(target, if ok { RunStatus::Running } else { RunStatus::Failed(None) });
    }

    pub fn run_analyzer(&mut self, spec: Result<CommandSpec, String>) {
        match spec {
            Ok(spec) => {
                self.logs.show_analyzer = true;
                self.run_in(ConsoleId::Analyzer, spec);
            }
            Err(e) => self.toast(e, true),
        }
    }

    pub fn cancel(&mut self, id: ConsoleId) {
        if let Some(h) = self.console_mut(id).cancel.take() {
            h.cancel();
            self.toast("Cancelled", false);
        }
    }

    // ---- Logs -------------------------------------------------------------------------------

    pub fn rel(&self, p: &std::path::Path) -> String {
        p.strip_prefix(&self.paths.root).unwrap_or(p).display().to_string()
    }

    /// Bring the cached view in line with the search field and the filter chip. A no-op when
    /// neither changed, so typing in any other field never rescans the buffer.
    pub fn sync_log_view(&mut self) -> bool {
        let q = &self.inputs.log_search.text;
        if self.logs.view.is_for(self.logs.filter, q) {
            return false;
        }
        let q = q.clone();
        self.logs.view.rebuild_deque(&self.logs.entries, self.logs.filter, &q);
        self.logs.version += 1;
        true
    }

    pub fn set_log_filter(&mut self, f: LogFilter) {
        self.logs.filter = f;
        self.sync_log_view();
    }

    fn replace_log_entries(&mut self, entries: Vec<LogEntry>) {
        self.logs.entries = VecDeque::from(entries);
        let q = self.logs.view.query_lower().to_string();
        self.logs.view.rebuild_deque(&self.logs.entries, self.logs.filter, &q);
        self.logs.version += 1;
        self.logs.selected.clear();
        self.logs.anchor = None;
    }

    pub fn clear_log(&mut self) {
        self.logs.entries.clear();
        self.logs.view.clear();
        self.logs.version += 1;
        self.logs.selected.clear();
        self.logs.anchor = None;
    }

    /// Append classified live lines, keeping the buffer at most [`MAX_LIVE_LINES`] by dropping
    /// the oldest in blocks, and fold them into the view without rescanning it.
    fn append_live(&mut self, mut lines: Vec<LogEntry>) {
        let l = &mut self.logs;
        let incoming = lines.len();
        if l.entries.len() + incoming > MAX_LIVE_LINES {
            let excess = l.entries.len() + incoming - MAX_LIVE_LINES;
            let drop_n = excess.div_ceil(DROP_BLOCK).saturating_mul(DROP_BLOCK).min(l.entries.len());
            if let Some(last) = l.entries.get(drop_n.saturating_sub(1)) {
                l.selected = l.selected.split_off(&(last.line_no + 1));
            }
            l.view.drop_front_iter(l.entries.range(..drop_n));
            l.entries.drain(..drop_n);
            l.version += 1;
        }
        let first = l.entries.back().map(|e| e.line_no + 1).unwrap_or(1);
        for (no, e) in (first..).zip(lines.iter_mut()) {
            e.line_no = no;
        }
        let start = l.entries.len();
        l.entries.extend(lines);
        l.view.append_deque(&l.entries, start);
    }

    pub fn stop_live(&mut self) {
        if let Some((_, h)) = self.logs.live.take() {
            h.cancel();
        }
    }

    /// Stream `spec` into the log buffer: its forwarder thread classifies each line and sends
    /// them in batches.
    fn follow_spec(&mut self, spec: CommandSpec, source: String) {
        self.stop_live();
        match spawn_streaming(spec) {
            Ok((handle, rx)) => {
                self.logs.live_run += 1;
                let run = self.logs.live_run;
                self.logs.live = Some((run, handle));
                self.logs.file = None;
                self.logs.source = source;
                self.clear_log();
                self.tab = Tab::Logs;
                let out = self.out.clone();
                std::thread::spawn(move || {
                    while let Ok(first) = rx.recv_blocking() {
                        let mut lines = Vec::new();
                        let mut end = None;
                        let mut push = |ev: StreamEvent, lines: &mut Vec<LogEntry>| match ev {
                            StreamEvent::Line { text, .. } => lines.push(LogEntry::parse(0, text)),
                            StreamEvent::Exited { code, cancelled } => end = Some((code, cancelled, None)),
                            StreamEvent::Error(e) => end = Some((None, false, Some(e))),
                        };
                        push(first, &mut lines);
                        while lines.len() < 1024 {
                            match rx.try_recv() {
                                Ok(ev) => push(ev, &mut lines),
                                Err(_) => break,
                            }
                        }
                        if !lines.is_empty() {
                            out.send(Msg::LiveLines { run, lines });
                        }
                        if let Some((code, cancelled, error)) = end {
                            out.send(Msg::LiveEnd { run, code, cancelled, error });
                        }
                    }
                });
            }
            Err(e) => self.toast(e, true),
        }
    }

    /// Follow `xnuhost.log` (or `dmesg`, `display`, `treble-init`) wherever the phone has it.
    pub fn follow_kind(&mut self, kind: &str) {
        self.logs.live_kind = kind.to_string();
        self.logs.remote = None;
        let spec = commands::phone_log_follow(&self.paths, self.serial().as_deref(), kind, 400);
        let source = if kind == "dmesg" { "live · kernel dmesg".to_string() } else { format!("live · {kind}.log") };
        self.follow_spec(spec, source);
    }

    /// Follow one log file on the phone by its path.
    pub fn follow_path(&mut self, remote: String) {
        let spec = commands::phone_log_follow_path(&self.paths, self.serial().as_deref(), &remote, 400);
        let source = format!("live · {remote}");
        self.follow_spec(spec, source);
        self.logs.remote = Some(remote);
    }

    /// The phone's newest `xnuhost.log` path, `logs/` by default.
    pub fn xnuhost_remote(&self) -> String {
        self.active_device()
            .and_then(|d| d.preferred_xnuhost_log())
            .map(|f| f.remote_path.clone())
            .unwrap_or_else(|| "/data/local/tmp/oneios/logs/xnuhost.log".to_string())
    }

    /// Pull a phone log into `out/session-logs/<date>/` on a worker thread, then open it.
    pub fn pull_remote(&mut self, remote: String) {
        if self.logs.pulling {
            return;
        }
        self.logs.pulling = true;
        let root = self.paths.root.clone();
        let serial = self.serial();
        let short = remote.rsplit('/').next().unwrap_or(&remote).to_string();
        self.toast(format!("Pulling {short} from the phone..."), false);
        self.out.spawn(move || Msg::Pulled(pull_remote_log_to_session(&root, serial.as_deref(), &remote)));
    }

    /// Write the buffer to `out/session-logs/<date>/` on a worker thread; the lines are shared,
    /// so handing them over copies no text.
    pub fn save_snapshot(&mut self) {
        let stem = self
            .logs
            .remote
            .as_deref()
            .and_then(|p| p.rsplit('/').next())
            .map(|s| s.trim_end_matches(".log").to_string())
            .unwrap_or_else(|| self.logs.live_kind.clone());
        let stem = format!("live-{stem}");
        let root = self.paths.root.clone();
        let entries: Vec<LogEntry> = self.logs.entries.iter().cloned().collect();
        self.out.spawn(move || Msg::Snapshot(save_entries_snapshot(&root, &stem, &entries)));
    }

    /// Open a saved log: read and classify it on a worker thread.
    pub fn open_log_file(&mut self, path: PathBuf) {
        self.stop_live();
        self.logs.load += 1;
        let load = self.logs.load;
        self.logs.loading = true;
        self.logs.source = format!("{} (loading...)", self.rel(&path));
        self.tab = Tab::Logs;
        self.out.spawn(move || Msg::Loaded { load, result: load_log_file(path, MAX_FILE_LINES) });
    }

    pub fn click_line(&mut self, line_no: usize, shift: bool) {
        let l = &mut self.logs;
        if shift && let Some(anchor) = l.anchor {
            let (lo, hi) = if anchor <= line_no { (anchor, line_no) } else { (line_no, anchor) };
            for i in l.view.entry_indices() {
                if let Some(e) = l.entries.get(i)
                    && (lo..=hi).contains(&e.line_no)
                {
                    l.selected.insert(e.line_no);
                }
            }
        } else if !l.selected.remove(&line_no) {
            l.selected.insert(line_no);
        }
        l.anchor = Some(line_no);
    }

    pub fn selected_text(&self) -> String {
        join(self.logs.entries.iter().filter(|e| self.logs.selected.contains(&e.line_no)).map(|e| &*e.text))
    }

    pub fn shown_text(&self) -> String {
        join(self.logs.view.entry_indices().filter_map(|i| self.logs.entries.get(i)).map(|e| &*e.text))
    }

    pub fn full_text(&self) -> String {
        join(self.logs.entries.iter().map(|e| &*e.text))
    }

    pub fn copy(&mut self, text: String, what: &str, tx: &mut Tx) {
        if text.is_empty() {
            self.toast(format!("Nothing to copy for {what}"), true);
            return;
        }
        let n = text.lines().count();
        tx.copy(text);
        self.toast(format!("Copied {what} ({n} lines)"), false);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn every_shortcut_parses() {
        for (chord, _) in SHORTCUTS {
            assert!(Chord::parse(chord).is_ok(), "{chord}");
        }
        assert_eq!(SHORTCUTS.len(), 11);
    }

    #[test]
    fn live_buffer_stays_capped_and_view_consistent() {
        let mut s = init();
        let batch = |n: usize| (0..n).map(|i| LogEntry::parse(0, format!("[{i}] gpu frame"))).collect::<Vec<_>>();
        s.logs.live = None;
        for _ in 0..40 {
            s.append_live(batch(1_000));
        }
        assert!(s.logs.entries.len() <= MAX_LIVE_LINES);
        let mut full = LogView::default();
        full.rebuild_deque(&s.logs.entries, s.logs.filter, "");
        assert_eq!(full.entry_indices().collect::<Vec<_>>(), s.logs.view.entry_indices().collect::<Vec<_>>());
        assert_eq!(full.counts, s.logs.view.counts);
        // Line numbers keep counting across drops.
        assert_eq!(s.logs.entries.back().unwrap().line_no, 40_000);
    }

    #[test]
    fn search_typing_rebuilds_once() {
        let mut s = init();
        s.append_live(vec![LogEntry::parse(0, "Touch: down"), LogEntry::parse(0, "frame")]);
        s.inputs.log_search = TextEdit::new("touch");
        assert!(s.sync_log_view());
        assert!(!s.sync_log_view(), "no change, no rebuild");
        assert_eq!(s.logs.view.entry_indices().collect::<Vec<_>>(), vec![0]);
    }

    #[test]
    fn build_progress_keeps_each_lane() {
        let mut s = init();
        for (_lane, phase) in [("kernel", "kernel: compile"), ("guest", "guest: Metal plugin")] {
            s.console_event(
                ConsoleId::Build,
                StreamEvent::Line {
                    is_stderr: true,
                    text: format!(
                        "@@BUILD_PROGRESS {{\"phase\":\"{phase}\",\"done\":1,\"total\":2,\"unit\":\"objects\",\"rate\":1.0,\"eta_secs\":1,\"elapsed_secs\":1}}"
                    ),
                },
            );
        }
        assert_eq!(s.build.progress_lanes.len(), 2);
        assert!(s.build.progress_lanes.contains_key("kernel"));
        assert!(s.build.progress_lanes.contains_key("guest"));
        assert_eq!(s.build.progress.as_ref().unwrap().phase(), Some("guest: Metal plugin"));
    }

    #[test]
    fn stale_console_runs_are_dropped() {
        let mut s = init();
        s.hub.run = 2;
        s.apply(Msg::Console {
            id: ConsoleId::Hub,
            run: 1,
            events: vec![StreamEvent::Line { is_stderr: false, text: "late".into() }],
        });
        assert!(s.hub.lines.is_empty());
    }
}
