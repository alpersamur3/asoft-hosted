// SPDX-License-Identifier: MIT
//! OneiOS: the GPU's per-process policy, as pure functions with no KGSL call (unit-tested on any host). The port of
//! drm2kgsl/oneios_gpu_policy.h; the patched renderer's C still includes that header for the two parts it uses itself
//! (og_class_name, og_kgsl_priority), and a test checks they say what [`Class::name`] and [`kgsl_priority`] say. Three
//! parts (docs/gpu.md 2.2b):
//!
//! 1. A context's CLASS, from its owner: the render server, the front app, the default, or a background process. The
//!    class gives the KGSL priority of the context's queues (DRAWCTXT_CREATE's priority bits, fixed when a queue is
//!    made) and decides whether its frames count for the GPU's level. The sources, in order:
//!    - the name "xnu:backboardd" (the render server; the name the guest's DroidVMVirtioGpu3D.cpp gives a context);
//!    - whether the render server reads the context's surfaces ([`Pages`] below: a blob of the render server over the
//!      same guest pages as one of the context's). A context the user sees is never background, whatever else says so;
//!    - process names ([`DEFAULT_BACKGROUND`], [`DEFAULT_FRONT`], or ONEIOS_GPU_BACKGROUND/_FRONT): only processes that
//!      never draw what the user sees (each named below with the reason);
//!    - the guest's hint: the submitting task's effective role (TASK_POLICY_ROLE, RunningBoard's), whether it is
//!      DarwinBG, and the submitting thread's QoS (OneiOSAdreno.cpp oneios_gpu_hint, one byte each in the virtio
//!      header's padding of every SUBMIT_3D and in CTX_CREATE's context_init bits 8-23). When the CPU agent publishes
//!      a thread group's role, that function is the one place to read it (docs/agents.md).
//!
//!    Until 2026-11-15 (fix-gpu-widgets) the name list held WidgetRenderer*, *Widget*, *Poster*, iconservices* and
//!    *Thumbnail*, all of which draw what the user sees (home-screen, lock-screen, Today and StandBy widgets, the lock
//!    screen's poster, icons): their queues sat at KGSL priority 12, under every app, and at KGSL's lowest level at a
//!    still screen. On the phone (8644ae9) the fences of every process but the render server then took 181 ms on
//!    average, and 5 of Metal's 100 ms fence-wait slices ran out in 10 s.
//! 2. The GPU's LEVEL ([`Policy`]): KGSL lets a client ask for its highest level (KGSL_CONSTRAINT_PWR_MAX), its lowest
//!    (PWR_MIN), or nothing (the governor decides). The top level is asked only for a frame that would miss its
//!    deadline otherwise: the work interval's deadline when the guest sends one, else the frame cadence (8.3 ms at
//!    120 Hz, at most 16.7 ms), judged by the frames' own GPU time (submission or the previous retirement, whichever is
//!    later, to the KGSL timestamp's retirement), per level. Easy frames, and every frame of a background context,
//!    leave the clock to the governor; background contexts get the lowest level while the screen is still, no other
//!    context has GPU work queued, no other process reads their surfaces, and none of their own fences has waited past
//!    bg_bound_us ([`Policy::lowest_for`]). KGSL's lowest level is the whole GPU's, not the context's.
//! 3. NO STARVATION: no class is put below the default's KGSL ringbuffer ([`kgsl_priority`]). KGSL serves its
//!    ringbuffers by strict priority (a lower one runs only while every higher one is empty), so a lower ringbuffer has
//!    no bound on its fences, and a queue's priority cannot change after it is made while its owner's class can. Within
//!    one ringbuffer KGSL takes its contexts in turn: that is the background contexts' minimum share.

/// A context's class (enum og_class: the values the renderer's patch 0008 takes).
#[repr(u32)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Class {
    #[default]
    Default = 0,
    Render = 1,
    Front = 2,
    Background = 3,
}

impl Class {
    /// og_class_name
    pub fn name(self) -> &'static str {
        match self {
            Class::Render => "render server",
            Class::Front => "front",
            Class::Background => "background",
            Class::Default => "default",
        }
    }
}

// The guest's hint (OneiOSAdreno.cpp oneios_gpu_hint): byte 0 the task, byte 1 the thread's QoS, byte 2 the deadline.
/// byte 0: the guest sent it (0: an older guest, no hint)
pub const HINT_VALID: u8 = 0x80;
/// byte 0: the task is DarwinBG
pub const HINT_DARWINBG: u8 = 0x40;
/// byte 0: the task's effective role, task_role_t (0-9)
pub const HINT_ROLE: u8 = 0x0f;
/// byte 2: time to the frame's deadline in 250 us units (0: none; 255: 63.75 ms or more)
pub const HINT_DEADLINE_US: u32 = 250;

// task_role_t (osfmk/mach/task_policy.h)
pub const ROLE_UNSPECIFIED: u8 = 0;
pub const ROLE_FOREGROUND: u8 = 1;
pub const ROLE_BACKGROUND: u8 = 2;
pub const ROLE_CONTROL: u8 = 3;
pub const ROLE_GRAPHICS_SERVER: u8 = 4;
pub const ROLE_THROTTLE: u8 = 5;
pub const ROLE_NONUI: u8 = 6;
pub const ROLE_DEFAULT: u8 = 7;
pub const ROLE_DARWINBG: u8 = 8;
pub const ROLE_USER_INIT: u8 = 9;
// THREAD_QOS_* (osfmk/mach/thread_policy_private.h)
pub const QOS_UNSPECIFIED: u8 = 0;
pub const QOS_MAINTENANCE: u8 = 1;
pub const QOS_BACKGROUND: u8 = 2;
pub const QOS_UTILITY: u8 = 3;
pub const QOS_LEGACY: u8 = 4;
pub const QOS_USER_INITIATED: u8 = 5;
pub const QOS_USER_INTERACTIVE: u8 = 6;

/// Process names (p_name, what proc_selfname gives the context: at most 32 characters). Forms: a name, "X*" (a
/// prefix), "*X*" (a part), separated by commas. The background list names only daemons whose GPU work never reaches
/// the screen:
/// - photoanalysisd: the Photos library's scene, face and memory analysis (Vision and Core ML), hours of it after a restore;
/// - mediaanalysisd: the same for video and for Live Text and Visual Look Up indexing;
/// - assetsd: the Photos library's server: derivatives and thumbnails written to files the Photos app reads later;
/// - searchd: Spotlight's indexer (its results are drawn by SpringBoard's Spotlight, not by it);
/// - analyticsd: diagnostics and usage data;
/// - suggestd: Siri Suggestions' indexing of mail, messages and contacts.
///
/// No pattern: a pattern names processes nobody listed. Even a listed one is not background once the render server
/// reads one of its surfaces ([`class_of`]'s `shown`).
pub const DEFAULT_BACKGROUND: &str = "photoanalysisd,mediaanalysisd,assetsd,searchd,analyticsd,suggestd";
pub const DEFAULT_FRONT: &str = "SpringBoard";

/// Whether `name` (no "xnu:") matches one comma-separated item of `list`.
pub fn name_listed(name: &[u8], list: &str) -> bool {
    list.split(',').any(|item| {
        let item = item.as_bytes();
        let lead = item.first() == Some(&b'*');
        let trail = item.len() > lead as usize && item.last() == Some(&b'*');
        let word = &item[lead as usize..item.len() - trail as usize];
        if word.is_empty() {
            false
        } else if lead {
            name.windows(word.len()).any(|w| w == word) // *X*: a part (or *X: also a part)
        } else if trail {
            name.starts_with(word) // X*
        } else {
            name == word // X
        }
    })
}

/// The class the guest's hint gives (byte 0 the task, byte 1 the thread's QoS).
pub fn class_by_hint(hint: u8, qos: u8) -> Class {
    if hint & HINT_VALID == 0 {
        return Class::Default;
    }
    if hint & HINT_DARWINBG != 0 {
        return Class::Background;
    }
    match hint & HINT_ROLE {
        ROLE_FOREGROUND | ROLE_CONTROL | ROLE_GRAPHICS_SERVER | ROLE_USER_INIT => return Class::Front,
        ROLE_BACKGROUND | ROLE_THROTTLE | ROLE_NONUI | ROLE_DARWINBG => return Class::Background,
        _ => {}
    }
    if (QOS_MAINTENANCE..=QOS_UTILITY).contains(&(qos & 7)) {
        Class::Background
    } else {
        Class::Default
    }
}

/// The class of a context named `name` (as CTX_CREATE gave it: "xnu:<process>") whose submitting task sent `hint`
/// (byte 0) and `qos` (byte 1); `shown`: the render server reads one of its surfaces. `background` and `front` are the
/// name lists (None: the defaults above). A widget renderer is a non-UI process to RunningBoard (and its threads may be
/// at utility QoS) while its surfaces are on the home screen: `shown` keeps it out of the background.
pub fn class_of(name: &[u8], hint: u8, qos: u8, shown: bool, background: Option<&str>, front: Option<&str>) -> Class {
    let name = name.strip_prefix(b"xnu:").unwrap_or(name);
    if name == b"backboardd" {
        return Class::Render;
    }
    if name_listed(name, front.unwrap_or(DEFAULT_FRONT)) {
        return Class::Front;
    }
    let c = if name_listed(name, background.unwrap_or(DEFAULT_BACKGROUND)) {
        Class::Background
    } else {
        class_by_hint(hint, qos)
    };
    if c == Class::Background && shown {
        Class::Default
    } else {
        c
    }
}

/// The KGSL priority (0 highest, 15 lowest; four to a ringbuffer, KGSL_CONTEXT_PRIORITY_SHIFT 12) of a class's queues:
/// the render server and the front app 4 (the second ringbuffer), everything else 8 (the third), background included.
/// Not 12 (the fourth, 2026-11-15 #42 to fix-gpu-widgets): KGSL runs a lower ringbuffer only while every higher one is
/// empty, so its fences had no bound, and the class a queue was made with (by name or by role at the context's
/// creation) stays its priority for good. None takes the first ringbuffer (0-3, Android's compositor's). Every class
/// gets an explicit one, so the order holds whatever the kernel's default for KGSL_CONTEXT_PRIORITY_UNDEF is.
/// The KGSL priority (0 highest, 15 lowest; four to a ringbuffer, KGSL_CONTEXT_PRIORITY_SHIFT 12) of a class's queues.
/// With `ui_rb = false` (`gpu-kgsl-ui-rb=0`, default), every class gets 8 (third ringbuffer), keeping iOS's render server
/// and front app out of Android's UI ringbuffer (4-7). With `ui_rb = true` (`gpu-kgsl-ui-rb=1`), render server and front
/// app get 4 (second ringbuffer), everything else 8.
pub fn kgsl_priority_for(c: Class, ui_rb: bool) -> u32 {
    match c {
        Class::Render | Class::Front if ui_rb => 4,
        _ => 8,
    }
}

pub fn kgsl_priority(c: Class) -> u32 {
    kgsl_priority_for(c, true)
}

// ---- whose surfaces another process reads ------------------------------------------------------------------------------
// A blob over guest pages (an IOSurface the process draws into, or one it imports) is known by its first guest page:
// two contexts with blobs over the same first page share that surface (the guest's oneios-gpu-pixels "pages of another
// process's surfaces" matches the same way). Pages::note is called for each such blob as it is made; it returns the
// entry another context left for the same page. The table is a cache: an entry is replaced by the next blob over its
// page, or, when the probe run is full, the oldest entry of the run goes; nothing is removed at unref, so the caller
// checks that the other resource still lives.
pub const PAGES: usize = 8192;
pub const PAGES_PROBE: usize = 8;

/// One entry of [`Pages`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Page {
    pub page: u64,
    pub seq: u64,
    pub res: u32,
    pub ctx: u32,
}

/// The table of first pages.
pub struct Pages {
    slot: Box<[Page; PAGES]>,
    seq: u64,
}

impl Default for Pages {
    fn default() -> Pages {
        Pages { slot: Box::new([Page::default(); PAGES]), seq: 0 }
    }
}

impl Pages {
    /// Context `ctx` made resource `res` over guest pages from `page`: the entry another context left for that page
    /// (None: none).
    pub fn note(&mut self, page: u64, res: u32, ctx: u32) -> Option<Page> {
        if page == 0 || res == 0 {
            return None;
        }
        let key = page >> 12;
        let start = (key.wrapping_mul(0x9e37_79b9_7f4a_7c15) >> 51) as usize & (PAGES - 1);
        let mut pick = start;
        let mut other = None;
        for i in 0..PAGES_PROBE {
            let at = (start + i) & (PAGES - 1);
            let s = self.slot[at];
            if s.page == page {
                pick = at;
                if s.ctx != ctx {
                    other = Some(s);
                }
                break;
            }
            if s.page == 0 {
                pick = at;
                break;
            }
            if s.seq < self.slot[pick].seq {
                pick = at;
            }
        }
        self.seq += 1;
        self.slot[pick] = Page { page, seq: self.seq, res, ctx };
        other
    }
}

// ---- the level --------------------------------------------------------------------------------------------------------
/// Target interactive compositor floor as a percentage of the GPU's top frequency (63% matches Samsung One UI
/// `debug.sf.gpu_freq_index = 7` = 629 MHz of 1000 MHz on S24 Ultra, scaling cleanly to any Adreno frequency table).
pub const MID_TARGET_PCT: u64 = 63;

/// Interactive touch-hold hysteresis after the last touch event (500 ms: matches Samsung `input_booster` 200 ms head +
/// 300 ms tail and prevents dropping `Mid -> Governor` mid-gesture).
pub const TOUCH_HOLD_NS: u64 = 500_000_000;

/// Consecutive easy frames at `Level::Mid` (outside touch hold) before stepping down `Mid -> Governor`.
const MID_DOWN_FRAMES: u32 = 16;

/// Hardware-derived interactive mid-tier clock from KGSL's descending `gpu_available_frequencies` (index 0 = fastest).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MidLevel {
    /// KGSL `/sys/class/kgsl/kgsl-3d0/min_pwrlevel` index (`0` = fastest, `len - 1` = slowest).
    pub pwrlevel_idx: usize,
    pub freq_hz: u64,
    pub top_hz: u64,
    pub bottom_hz: u64,
    /// `top_hz / freq_hz` in x16 fixed-point (`>= 16`).
    pub mid_x16: u32,
}

/// Parses KGSL's `gpu_available_frequencies` text (descending Hz) preserving `pwrlevel` index order.
pub fn parse_frequencies(text: &str) -> Vec<u64> {
    let mut out = Vec::new();
    for tok in text.split(|c: char| !c.is_ascii_digit()).filter(|w| !w.is_empty()) {
        if let Ok(hz) = tok.parse::<u64>() {
            if hz != 0 {
                out.push(hz);
            }
        }
    }
    out
}

/// Picks the interactive mid-tier `pwrlevel` closest to [`MID_TARGET_PCT`] (~63%) of `top_hz` from KGSL's descending
/// frequency table (`freqs_hz[0]` fastest, `freqs_hz[len - 1]` slowest). Never picks index `0` (top) or `len - 1`
/// (bottom); returns `None` when fewer than 3 frequencies exist or the table is not descending.
pub fn pick_mid_level(freqs_hz: &[u64]) -> Option<MidLevel> {
    if freqs_hz.len() < 3 {
        return None;
    }
    let top_hz = freqs_hz[0];
    let bottom_hz = *freqs_hz.last()?;
    if top_hz <= bottom_hz {
        return None;
    }
    let target = top_hz * MID_TARGET_PCT / 100;
    let mut best_idx = 1usize;
    let mut best_diff = freqs_hz[1].abs_diff(target);
    for (idx, &hz) in freqs_hz.iter().enumerate().take(freqs_hz.len() - 1).skip(2) {
        let diff = hz.abs_diff(target);
        if diff < best_diff {
            best_diff = diff;
            best_idx = idx;
        }
    }
    let freq_hz = freqs_hz[best_idx];
    if freq_hz == 0 || freq_hz >= top_hz {
        return None;
    }
    let mid_x16 = ((top_hz * 16 + freq_hz / 2) / freq_hz).clamp(16, (top_hz * 16 / bottom_hz).max(16)) as u32;
    Some(MidLevel { pwrlevel_idx: best_idx, freq_hz, top_hz, bottom_hz, mid_x16 })
}

/// The level now.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Level {
    #[default]
    Governor = 0,
    /// Interactive mid-tier floor (~63% clock via KGSL `min_pwrlevel` + L3 bus constraint, vCPU uclamp 384, IFPC on).
    Mid = 1,
    /// Turbo top clock (`KGSL_CONSTRAINT_PWR_MAX` + L3 bus constraint + hold, vCPU uclamp 640).
    Top = 2,
}

impl Level {
    /// Numeric tier for `drm2kgsl_renderer_set_tier` (`0 = Governor`, `1 = Mid`, `2 = Top`).
    pub fn tier(self) -> u8 {
        self as u8
    }
}

/// gpu-level=deadline|hold|governor
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Mode {
    #[default]
    Deadline = 0,
    Hold = 1,
    Governor = 2,
}

/// What the caller does for a frame: nothing new, hold the interactive mid-tier floor, hold the top level, or release
/// back to the governor.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Action {
    None,
    Mid,
    Top,
    Governor,
}

/// What a frame was given, for [`Policy::frame_done`] (budget_us 0: the frame does not count).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Frame {
    pub level: Level,
    pub cold: bool,
    /// True for render-server (`Class::Render`, `backboardd`) submissions. Sub-frame submits from other contexts
    /// (posters, widgets, apps) can still escalate on misses and prevent premature step-downs when heavy, but must
    /// never pull `top_us`/`mid_us`/`gov_us` downward or accumulate easy frames toward stepping down.
    pub render: bool,
    pub budget_us: u32,
}

/// The level's settings, state and counters.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Policy {
    // settings (Policy::new's defaults)
    pub mode: Mode,
    /// the budget of a frame without a deadline, at 120 Hz: 8333
    pub budget_us: u32,
    /// the longest cadence budget (60 Hz): 16667
    pub slow_budget_us: u32,
    /// the top clock over the lowest, x16 (KGSL's gpu_available_frequencies; 64 = 4.0)
    pub ratio_x16: u32,
    /// a frame fits when it takes at most this share of its budget: 80
    pub fit_pct: u32,
    /// easy frames in a row at the top before the governor gets the clock back: 8
    pub down_frames: u32,
    /// a pause after which the next frame starts a burst (the governor is at its bottom): 100 ms
    pub idle_us: u32,
    /// another context's frames count within this of a render-server frame: 1 s
    pub follow_us: u32,
    /// the screen still this long: background contexts at the lowest level: 500 ms
    pub quiet_us: u32,
    /// a background fence that waited this long ends the lowest level (lowest_for): 50 ms
    pub bg_bound_us: u32,
    // state
    pub level: Level,
    /// the level the caller was last told
    pub told: Level,
    pub last_render_ns: u64,
    pub last_frame_ns: u64,
    pub last_bg_min_ns: u64,
    /// the render server's frame interval in a burst (average)
    pub interval_us: u32,
    /// GPU time of a frame (average) at the top, at the governor's, at a burst's start
    pub top_us: u32,
    pub gov_us: u32,
    pub cold_us: u32,
    /// a frame's GPU time at the governor's clock during a burst over its time at the top, x16, as measured (0: not
    /// yet; then [`DOWN_GUESS_X16`]). The governor is not at its bottom in a burst: KGSL's ratio (ratio_x16, 12.5 on
    /// the S24 Ultra) said no frame over 0.53 ms at the top would ever fit at 120 Hz, so the level never came down
    pub gov_x16: u32,
    /// gpu-down=bottom (docs/switches.md): the way down judges a frame at KGSL's lowest clock, as before 3b36ff0
    pub down_at_bottom: bool,
    /// True when the host exposes a writable interactive mid-tier floor (`min_pwrlevel` at ~63% top clock).
    pub has_mid: bool,
    /// Hardware `top_hz / mid_hz` x16 ratio from `gpu_available_frequencies` (e.g. 25 = x1.56 for 629/1000 MHz).
    pub mid_hw_x16: u32,
    /// Measured `mid_us / top_us` x16 ratio (0 until measured; falls back to `mid_hw_x16`).
    pub mid_x16: u32,
    /// GPU time of a frame (average) at `Level::Mid`.
    pub mid_us: u32,
    /// Monotonic ns deadline until which touch/gesture hysteresis keeps `Level::Mid` from dropping to `Level::Governor`.
    pub touch_hold_until_ns: u64,
    /// Opt-in animation-window residency floor (`gpu-anim-hold-ms`, default `0` = off): when non-zero, touch activity
    /// and foreground app-launch transitions (`Class::Front`) hold `Level::Top` and the 120 Hz `budget_us` for this
    /// many nanoseconds so app open/close animations do not drop `Top -> Mid -> Governor` across launch-stall gaps.
    pub anim_hold_ns: u64,
    /// Monotonic ns deadline for the active animation-window `Level::Top` residency floor (`0` when inactive).
    pub anim_hold_until_ns: u64,
    /// Consecutive `Mid` frames exceeding `fit` (escalates `Mid -> Top` at 2, or immediately on hard budget miss).
    pub mid_over_fit: u32,
    /// Consecutive easy `Mid` frames after `touch_hold_until_ns` before stepping `Mid -> Governor`.
    pub mid_easy: u32,
    /// Required consecutive easy `Mid` frames before stepping `Mid -> Governor` (backs off on `Governor` misses).
    pub mid_down_need: u32,
    pub easy: u32,
    pub down_need: u32,
    /// consecutive fast frames at TOP (would fit at DOWN_GUESS_X16), reset on a heavy TOP frame or a governor miss:
    /// lets a one-time boot spike in gov_x16 decay after a sustained fast stretch even when misses > 0
    pub fast_at_top: u32,
    // counters (since the start)
    pub frames: u64,
    pub frames_mid: u64,
    pub frames_top: u64,
    pub ups: u64,
    pub downs: u64,
    pub misses: u64,
    pub late: u64,
    /// background submissions kept off the lowest level by lowest_for's rules
    pub lowest_refused: u64,
    /// other work that ended a background lowest level with the top (frame_start)
    pub lowest_undone: u64,
}

/// The guest's Metal runtime waits for a fence in slices of 100 ms (metal2vulkan command_buffer/completion.rs
/// WAIT_SLICE) and waits again after each; the tunnel counts each slice that runs out as one of oneios-gpu-report's
/// "fence timeouts". A fence that took this long from submission to retirement on the host is one of those (xnuhost's
/// 10 s "fences over 100 ms" line).
pub const FENCE_SLOW_US: u64 = 100_000;

/// The governor's clock in a burst before one is measured: half the top's (x16). The first frames at the governor teach
/// the real ratio ([`Policy::gov_x16`]); a frame that (nearly) misses there sends the level back up at once.
pub const DOWN_GUESS_X16: u32 = 32;

/// Only widen the frame budget above `budget_us` (`8333 us`, 120 Hz) when frames arrive slower than this interval
/// (`~28 fps`, idle / still screens). Faster interactive bursts (e.g. 44-63 fps swipes at 15-25 ms intervals) keep
/// the 120 Hz `budget_us` so KGSL stays at TOP instead of stepping down to Governor and entering a clock-drop spiral.
pub const SLOW_INTERVAL_US: u32 = 35_000;

/// Consecutive fast frames at TOP required after a governor miss (`misses > 0`) before `gov_x16` begins decaying back
/// toward [`DOWN_GUESS_X16`]: strictly above short heavy bursts so genuinely heavy workloads stay stably at TOP, while
/// a single boot-time miss can no longer pin the GPU at TOP (and vCPU `uclamp.min 1024`) for the entire session.
const POST_MISS_DECAY_DELAY: u32 = 256;
/// After [`POST_MISS_DECAY_DELAY`] fast frames at TOP following a miss, decay `gov_x16` by 1 every N fast frames.
const POST_MISS_DECAY_STEP: u32 = 8;
/// Consecutive fast frames at TOP (fitting at hardware `mid_hw_x16`) before an elevated `mid_x16` decays back toward
/// `mid_hw_x16`: long enough to prevent 133 ms `Top <-> Mid` oscillation after a Mid miss, while still recovering on
/// genuinely light 120 Hz workloads.
const MID_DECAY_DELAY: u32 = 32;
/// After [`MID_DECAY_DELAY`] fast frames at TOP, decay `mid_x16` by 1 every N fast frames toward `mid_hw_x16`.
const MID_DECAY_STEP: u32 = 4;

fn avg(avg: u32, sample: u32) -> u32 {
    if avg != 0 {
        ((avg as u64 * 3 + sample as u64 + 2) / 4) as u32
    } else if sample != 0 {
        sample
    } else {
        1
    }
}

impl Policy {
    /// og_policy_init: the settings' defaults, nothing seen yet.
    pub fn new(mode: Mode) -> Policy {
        Policy {
            mode,
            budget_us: 8333,
            slow_budget_us: 16667,
            ratio_x16: 64,
            fit_pct: 80,
            down_frames: 8,
            down_need: 8,
            mid_down_need: MID_DOWN_FRAMES,
            idle_us: 100_000,
            follow_us: 1_000_000,
            quiet_us: 500_000,
            bg_bound_us: 50_000,
            ..Policy::default()
        }
    }

    /// Use the guest's refresh when no explicit work-interval deadline is available.
    pub fn set_refresh_budget(&mut self, hz: u32) -> bool {
        if !(24..=240).contains(&hz) {
            return false;
        }
        self.budget_us = (1_000_000 + hz / 2) / hz;
        self.slow_budget_us = self.budget_us.max(16_667);
        true
    }

    /// Enables the 3-tier `Governor <-> Mid <-> Top` ladder using hardware ratio `mid_hw_x16` (`top_hz / mid_hz * 16`).
    /// Disabled automatically when `down_at_bottom` (`gpu-down=bottom`) is active.
    pub fn configure_mid(&mut self, mid_hw_x16: u32) {
        if !self.down_at_bottom && mid_hw_x16 > 16 {
            self.has_mid = true;
            self.mid_hw_x16 = mid_hw_x16;
            self.mid_x16 = mid_hw_x16;
        } else {
            self.has_mid = false;
            self.mid_hw_x16 = 0;
            self.mid_x16 = 0;
        }
    }

    /// Physical upper bound for the learned `Mid -> Top` slowdown ratio (`mid_x16`): bounded tightly around hardware
    /// `mid_hw_x16` (`~1.6x * mid_hw_x16`, capped at `48/16 = 3.0x`, `40/16 = 2.5x` on S24 Ultra) rather than KGSL's
    /// full bottom-clock `ratio_x16` (`200/16 = 12.5x`), so a heavy Mid frame can never poison `mid_x16` and pin the
    /// GPU permanently at `Level::Top`.
    fn mid_max_x16(&self) -> u32 {
        let hw = self.mid_hw_x16.max(16);
        let ceiling = ((hw * 8) / 5).max(hw + 8).min(48);
        ceiling.min(self.ratio_x16.max(16))
    }

    fn fit(&self, budget_us: u32) -> u32 {
        (budget_us as u64 * self.fit_pct as u64 / 100) as u32
    }

    /// A frame of `top_us` at the top, at the interactive mid-tier clock: measured `mid_x16`, else hardware
    /// `mid_hw_x16`, bounded by [`Self::mid_max_x16`].
    pub fn at_mid(&self, top_us: u32) -> u32 {
        let max_r = self.mid_max_x16();
        let r = if self.mid_x16 != 0 { self.mid_x16.clamp(16, max_r) } else { self.mid_hw_x16.max(16).min(max_r) };
        (top_us as u64 * r as u64 / 16) as u32
    }

    /// A frame of `mid_us` at the interactive mid-tier clock, estimated at the governor's burst clock.
    /// `Governor` removes the `Mid` clock floor (629 MHz -> down to 80 MHz on S24 Ultra), so never assume
    /// `Governor` is faster than [`DOWN_GUESS_X16`] (2.0x of Top, 1.28x of Mid on S24 Ultra): a stale low
    /// `gov_x16` measured on trivial warm-governor frames (e.g. x1.12 in boot13) otherwise evaluated `scale == mid_r`
    /// (1.0x) and dropped heavy Safari frames from `Mid` straight into `Governor` misses.
    pub fn at_governor_from_mid(&self, mid_us: u32) -> u32 {
        let mid_r = self.mid_x16.max(self.mid_hw_x16).max(16);
        let guess = DOWN_GUESS_X16.min(self.ratio_x16.max(16));
        let gov_r = self.gov_x16.max(guess);
        let scale = gov_r.max(mid_r);
        (mid_us as u64 * scale as u64 / mid_r as u64) as u32
    }

    /// A frame of `top_us` at the top, at the governor's clock in a burst: the measured ratio ([`Policy::gov_x16`]),
    /// else [`DOWN_GUESS_X16`], never more than KGSL's own top over lowest.
    pub fn at_governor(&self, top_us: u32) -> u32 {
        let r = if self.gov_x16 != 0 { self.gov_x16 } else { DOWN_GUESS_X16.min(self.ratio_x16.max(16)) };
        (top_us as u64 * r as u64 / 16) as u32
    }

    /// A frame of `top_us` at the top, at the lowest clock (ratio_x16).
    pub fn at_bottom(&self, top_us: u32) -> u32 {
        (top_us as u64 * self.ratio_x16 as u64 / 16) as u32
    }

    /// True while the opt-in animation-window residency floor (`anim_hold_ns > 0`) is active at `now_ns`.
    pub fn in_anim_hold(&self, now_ns: u64) -> bool {
        self.anim_hold_ns != 0 && self.anim_hold_until_ns != 0 && now_ns < self.anim_hold_until_ns
    }

    /// Animation/transaction activity arrived at `now_ns` (touch or new `Class::Front` app launch): when opt-in
    /// `anim_hold_ns > 0`, extends `anim_hold_until_ns` and promotes immediately to `Level::Top` so the animation
    /// window never starts cold at `Governor`/`Mid` or steps down mid-launch.
    pub fn anim_activity(&mut self, now_ns: u64) -> Action {
        if self.mode != Mode::Deadline || self.anim_hold_ns == 0 {
            return Action::None;
        }
        let until = now_ns.saturating_add(self.anim_hold_ns);
        if until > self.anim_hold_until_ns {
            self.anim_hold_until_ns = until;
        }
        self.easy = 0;
        self.mid_easy = 0;
        self.mid_over_fit = 0;
        self.last_bg_min_ns = 0;
        if self.level != Level::Top {
            self.level = Level::Top;
            self.told = Level::Top;
            self.ups += 1;
            return Action::Top;
        }
        Action::None
    }

    /// Touch input arrived at `now_ns`: extends interactive hysteresis (`TOUCH_HOLD_NS`) and, when 3-tier `Mid` is
    /// enabled and the GPU is at `Governor`, immediately pre-boosts `Governor -> Mid` so opening frames of a gesture
    /// never suffer cold-start governor lag. When opt-in `anim_hold_ns > 0`, extends `anim_hold_until_ns` and promotes
    /// to `Level::Top` instead.
    pub fn touch_activity(&mut self, now_ns: u64) -> Action {
        if self.mode != Mode::Deadline {
            return Action::None;
        }
        let until = now_ns.saturating_add(TOUCH_HOLD_NS);
        if until > self.touch_hold_until_ns {
            self.touch_hold_until_ns = until;
        }
        if self.anim_hold_ns != 0 {
            return self.anim_activity(now_ns);
        }
        if self.has_mid && self.level == Level::Governor {
            self.level = Level::Mid;
            self.told = Level::Mid;
            self.ups += 1;
            self.easy = 0;
            self.mid_easy = 0;
            self.mid_over_fit = 0;
            self.last_bg_min_ns = 0;
            return Action::Mid;
        }
        Action::None
    }

    /// Next monotonic ns deadline at which an idle `Level::Mid` hold should expire back to `Level::Governor`
    /// (`None` when not at `Level::Mid`, so the idle watchdog sleeps indefinitely with zero timer wakeups).
    pub fn next_idle_deadline_ns(&self) -> Option<u64> {
        if self.level != Level::Mid {
            return None;
        }
        let frame_until = if self.last_frame_ns != 0 { self.last_frame_ns.saturating_add(TOUCH_HOLD_NS) } else { 0 };
        let anim_until = if self.anim_hold_ns != 0 { self.anim_hold_until_ns } else { 0 };
        let deadline = self.touch_hold_until_ns.max(frame_until).max(anim_until);
        (deadline != 0).then_some(deadline)
    }

    /// Expires an idle `Level::Mid` hold back to `Level::Governor` once both touch hysteresis and active frames have
    /// been quiet past `TOUCH_HOLD_NS`.
    pub fn expire_idle(&mut self, now_ns: u64) -> Option<Action> {
        let deadline = self.next_idle_deadline_ns()?;
        if now_ns < deadline {
            return None;
        }
        self.level = Level::Governor;
        self.told = Level::Governor;
        self.downs += 1;
        self.mid_easy = 0;
        self.mid_over_fit = 0;
        self.mid_down_need = MID_DOWN_FRAMES;
        Some(Action::Governor)
    }

    /// A fenced submission of a context of class `cls` is about to reach KGSL at `now_ns`; `deadline_us` is the time
    /// to its frame's deadline from the guest (0: none). Returns what to do with the level, and what the frame was
    /// given for [`frame_done`](Self::frame_done) (budget_us 0: the frame does not count).
    pub fn frame_start(&mut self, cls: Class, now_ns: u64, deadline_us: u32) -> (Action, Frame) {
        let none = (Action::None, Frame::default());
        if cls == Class::Background || self.mode == Mode::Governor {
            return none;
        }
        if cls != Class::Render
            && (self.last_render_ns == 0 || now_ns - self.last_render_ns > self.follow_us as u64 * 1000)
        {
            // Not a counted frame. But a background context's lowest level may still be in force (KGSL keeps it until
            // it expires, and only a faster level ends it sooner): this work, which another process may wait for (a
            // widget's drawing at a still screen), would run at the lowest clock. The top ends it, once per lowest
            // episode.
            if self.mode == Mode::Deadline && self.last_bg_min_ns != 0 && now_ns - self.last_bg_min_ns < 200_000_000 {
                self.last_bg_min_ns = 0;
                self.told = Level::Top;
                self.lowest_undone += 1;
                return (Action::Top, Frame::default());
            }
            return none;
        }
        let gap_us = if self.last_frame_ns != 0 { (now_ns - self.last_frame_ns) / 1000 } else { u64::MAX };
        let cold = gap_us >= self.idle_us as u64;
        if cls == Class::Render {
            if !cold && self.last_render_ns != 0 {
                let since = (now_ns - self.last_render_ns) / 1000;
                if since >= 500 && since < self.idle_us as u64 {
                    // a second submission of one frame is not an interval, and a >= idle_us render-server pause
                    // bridged by other clients' submits must not poison `interval_us` into widening the budget
                    let sample = since.min(u32::MAX as u64) as u32;
                    // Entering an active burst (<= SLOW_INTERVAL_US, >28 fps) from a slow idle cadence
                    // (> SLOW_INTERVAL_US) must restore the 120 Hz budget immediately instead of taking 5-7 EMA
                    // frames stuck at slow_budget_us (Batch 12: 88 fps burst with interval_us 49-75 ms).
                    self.interval_us = if sample <= SLOW_INTERVAL_US && self.interval_us > SLOW_INTERVAL_US {
                        sample
                    } else {
                        avg(self.interval_us, sample)
                    };
                }
            }
            self.last_render_ns = now_ns;
        }
        self.last_frame_ns = now_ns;
        let in_touch_hold = self.touch_hold_until_ns != 0 && now_ns < self.touch_hold_until_ns;
        let in_anim = self.in_anim_hold(now_ns);
        let mut budget = self.budget_us;
        if deadline_us != 0 {
            budget = deadline_us.max(1000);
        } else if !cold && !in_touch_hold && !in_anim && self.interval_us > SLOW_INTERVAL_US {
            budget = self.interval_us.min(self.slow_budget_us);
        }
        let fit = self.fit(budget);
        let mut want = self.level;
        let bg_min_active = self.last_bg_min_ns != 0 && now_ns.saturating_sub(self.last_bg_min_ns) < 200_000_000;
        if self.mode == Mode::Hold {
            want = Level::Top; // 0005's rule: every frame at the top
        } else if in_anim {
            want = Level::Top; // opt-in gpu-anim-hold-ms: keep Top across touch/app-launch animation window
        } else if cold {
            // After a pause the governor sits at its bottom clock: prefer Interactive Mid (~63% clock) when available
            // instead of slamming 1000 MHz Turbo immediately, escalating to Top only if Mid is known too slow or
            // PWR_MIN must be cancelled.
            let predict = if self.cold_us != 0 {
                self.cold_us
            } else if self.top_us != 0 {
                self.at_bottom(self.top_us)
            } else {
                0
            };
            if self.has_mid {
                let mid_too_slow = self.top_us != 0 && self.at_mid(self.top_us) > fit;
                // Across a brief 100..500 ms stall mid-session (`gap_us < quiet_us`), keep `Top` if we were already
                // escalated there with active miss backoff instead of dropping `Top -> Mid` and immediately missing.
                let keep_top =
                    self.level == Level::Top && gap_us < self.quiet_us as u64 && self.down_need > self.down_frames;
                want = if bg_min_active || mid_too_slow || keep_top {
                    Level::Top
                } else if in_touch_hold || predict == 0 || predict > fit {
                    Level::Mid
                } else {
                    Level::Governor
                };
            } else {
                want = if bg_min_active || predict == 0 || predict > fit { Level::Top } else { Level::Governor };
            }
            self.easy = 0;
            self.mid_easy = 0;
            self.mid_over_fit = 0;
            if gap_us >= self.quiet_us as u64 {
                self.down_need = self.down_frames;
                self.mid_down_need = MID_DOWN_FRAMES;
                if !in_touch_hold && !in_anim {
                    // A >= quiet_us (500 ms) idle gap ends any prior 120 Hz burst: clear a stale fast `interval_us`
                    // (e.g. 9.2 ms frozen from a swipe 30 s earlier) so 1 Hz playback/clock updates do not grade
                    // follow-up client submits against an 8.33 ms 120 Hz deadline and ping-pong Mid <-> Top every
                    // second. Any real burst restores 120 Hz immediately via touch/anim hold or the fast-frame snap.
                    self.interval_us = self.interval_us.max(self.idle_us);
                }
            } else {
                // Keep half the miss backoff across brief 100..500 ms inter-swipe pauses so Top <-> Mid and
                // Mid <-> Governor do not immediately reset and ping-pong on the next gesture.
                self.down_need = (self.down_need / 2).max(self.down_frames);
                self.mid_down_need = (self.mid_down_need / 2).max(MID_DOWN_FRAMES);
            }
        } else if bg_min_active {
            want = Level::Top;
        } else if self.has_mid {
            if self.level == Level::Governor && (in_touch_hold || self.gov_us > fit) {
                want = if self.mid_us > fit { Level::Top } else { Level::Mid };
            }
        } else if self.level == Level::Governor && self.gov_us > fit {
            want = Level::Top;
        }
        if want == Level::Top && bg_min_active {
            self.last_bg_min_ns = 0;
        }
        if want != self.level {
            if want as u8 > self.level as u8 {
                self.ups += 1;
            } else {
                self.downs += 1;
            }
            self.easy = 0;
            self.mid_easy = 0;
            self.mid_over_fit = 0;
        }
        self.level = want;
        self.frames += 1;
        match want {
            Level::Top => self.frames_top += 1,
            Level::Mid => self.frames_mid += 1,
            Level::Governor => {}
        }
        let frame = Frame { level: want, cold, render: cls == Class::Render, budget_us: budget };
        let action = match want {
            Level::Top => Action::Top, // always renews drm2kgsl's PWR_MAX hold timer
            Level::Mid => {
                if self.told != Level::Mid {
                    Action::Mid
                } else {
                    Action::None
                }
            }
            Level::Governor => {
                if self.told != Level::Governor {
                    Action::Governor
                } else {
                    Action::None
                }
            }
        };
        self.told = want;
        (action, frame)
    }

    /// The frame `f` is done: `gpu_us` from its submission (or the previous retirement of its ring, if later) to its
    /// KGSL timestamp's retirement.
    pub fn frame_done(&mut self, f: &Frame, gpu_us: u32) {
        if f.budget_us == 0 {
            return;
        }
        let fit = self.fit(f.budget_us);
        if gpu_us > f.budget_us {
            self.late += 1;
        }
        if f.level == Level::Top {
            if f.render {
                self.top_us = avg(self.top_us, gpu_us);
            }
            if self.mode != Mode::Deadline {
                return;
            }
            if self.in_anim_hold(self.last_frame_ns) {
                self.easy = 0;
                return;
            }
            if !f.render {
                // Non-render sub-frames (posters, widgets, apps) must never pull `top_us` down or count as easy
                // frames toward stepping down from `Top`; a heavy client submit still resets step-down progress.
                if self.has_mid {
                    if self.at_mid(gpu_us) > fit {
                        self.easy = 0;
                        if gpu_us > f.budget_us {
                            self.fast_at_top = 0;
                        } else {
                            self.fast_at_top = self.fast_at_top.saturating_sub(4);
                        }
                    }
                } else {
                    let cost = if self.down_at_bottom { self.at_bottom(gpu_us) } else { self.at_governor(gpu_us) };
                    if cost > fit {
                        self.easy = 0;
                    }
                    if (gpu_us as u64 * DOWN_GUESS_X16 as u64 / 16) as u32 > fit {
                        self.fast_at_top = 0;
                    }
                }
                return;
            }
            if self.has_mid {
                // Step down smoothly one tier (`Top -> Mid`) once frames fit comfortably at the ~63% mid-tier clock.
                let cost = self.at_mid(gpu_us);
                self.easy = if cost <= fit { self.easy + 1 } else { 0 };
                let hw_ratio = self.mid_hw_x16.max(16);
                let fast_for_hw = (gpu_us as u64 * hw_ratio as u64 / 16) as u32 <= fit;
                if fast_for_hw {
                    self.fast_at_top = self.fast_at_top.saturating_add(1);
                } else if gpu_us > f.budget_us {
                    self.fast_at_top = 0;
                } else {
                    self.fast_at_top = self.fast_at_top.saturating_sub(4);
                }
                if self.mid_x16 > hw_ratio
                    && fast_for_hw
                    && (self.misses == 0
                        || (self.fast_at_top >= MID_DECAY_DELAY
                            && (self.fast_at_top - MID_DECAY_DELAY).is_multiple_of(MID_DECAY_STEP)))
                {
                    self.mid_x16 = (self.mid_x16 - 1).max(hw_ratio);
                }
                if self.level == Level::Top && self.easy >= self.down_need {
                    self.level = Level::Mid;
                    self.downs += 1;
                    self.easy = 0;
                    self.mid_easy = 0;
                    self.mid_over_fit = 0;
                    if self.mid_us > fit {
                        self.mid_us = 0;
                    }
                }
                return;
            }
            // Classic 2-tier path (`!has_mid`): whether it would fit at the governor's burst clock.
            let cost = if self.down_at_bottom { self.at_bottom(gpu_us) } else { self.at_governor(gpu_us) };
            self.easy = if cost <= fit { self.easy + 1 } else { 0 };
            let fast_for_guess = (gpu_us as u64 * DOWN_GUESS_X16 as u64 / 16) as u32 <= fit;
            if fast_for_guess {
                self.fast_at_top = self.fast_at_top.saturating_add(1);
            } else {
                self.fast_at_top = 0;
            }
            if !self.down_at_bottom && self.gov_x16 > DOWN_GUESS_X16 && fast_for_guess {
                let decay = if self.misses == 0 {
                    true
                } else {
                    self.fast_at_top >= POST_MISS_DECAY_DELAY
                        && (self.fast_at_top - POST_MISS_DECAY_DELAY).is_multiple_of(POST_MISS_DECAY_STEP)
                };
                if decay {
                    // A spike at the governor's clock (e.g. during boot) must not lock the GPU at TOP forever:
                    // decay gov_x16 back toward DOWN_GUESS_X16 across fast frames at TOP so the governor is retried.
                    self.gov_x16 = (self.gov_x16 - 1).max(DOWN_GUESS_X16);
                }
            }
            if self.level == Level::Top && self.easy >= self.down_need {
                self.level = Level::Governor;
                self.downs += 1;
                self.easy = 0;
                // Clear a stale gov_us (> fit from an earlier miss) so the next burst frame actually runs at
                // Level::Governor and re-measures the governor instead of bouncing straight back to TOP in frame_start.
                if self.gov_us > fit {
                    self.gov_us = 0;
                }
            }
            return;
        }
        if f.level == Level::Mid {
            if f.render {
                self.mid_us = avg(self.mid_us, gpu_us);
                if !f.cold && self.top_us != 0 {
                    let r = (gpu_us as u64 * 16 / self.top_us as u64).clamp(16, self.mid_max_x16() as u64) as u32;
                    self.mid_x16 =
                        if self.mid_x16 != 0 { ((self.mid_x16 as u64 * 3 + r as u64 + 2) / 4) as u32 } else { r };
                }
            }
            if self.mode != Mode::Deadline {
                return;
            }
            // Escalate Mid -> Top immediately on a hard budget miss (> budget_us) or after 2 consecutive frames over
            // `fit` (80% of budget); ignore isolated minor blips that still beat the refresh deadline.
            if gpu_us > f.budget_us || (gpu_us > fit && self.mid_over_fit + 1 >= 2) {
                self.misses += 1;
                if self.level != Level::Top {
                    self.level = Level::Top;
                    self.ups += 1;
                }
                self.easy = 0;
                self.mid_easy = 0;
                self.mid_over_fit = 0;
                self.fast_at_top = 0;
                self.down_need = if self.down_need < 64 { (self.down_need * 2).min(64) } else { 64 };
            } else if gpu_us > fit {
                self.mid_over_fit += 1;
                self.mid_easy = 0;
            } else if !f.render {
                // Non-render sub-frames never count toward stepping down `Mid -> Governor` or clear `mid_over_fit`,
                // and a heavy client submit that would miss at the governor still resets `mid_easy`.
                if self.at_governor_from_mid(gpu_us) > fit {
                    self.mid_easy = 0;
                }
            } else {
                self.mid_over_fit = 0;
                // Never drop Mid -> Governor while interactive touch or animation-window hysteresis is active.
                let touch_held = (self.touch_hold_until_ns != 0 && self.last_frame_ns < self.touch_hold_until_ns)
                    || self.in_anim_hold(self.last_frame_ns);
                if !touch_held && self.at_governor_from_mid(gpu_us) <= fit {
                    self.mid_easy += 1;
                    let need = self.mid_down_need.max(MID_DOWN_FRAMES);
                    if self.level == Level::Mid && self.mid_easy >= need {
                        self.level = Level::Governor;
                        self.downs += 1;
                        self.mid_easy = 0;
                        if self.gov_us > fit {
                            self.gov_us = 0;
                        }
                    }
                } else {
                    self.mid_easy = 0;
                }
            }
            return;
        }
        if f.render {
            self.gov_us = avg(self.gov_us, gpu_us);
            if f.cold {
                self.cold_us = avg(self.cold_us, gpu_us);
            } else if self.top_us != 0 {
                // What the governor's clock costs this work in a burst, against the top's (bounded by KGSL's own ratio).
                let r = (gpu_us as u64 * 16 / self.top_us as u64).clamp(16, self.ratio_x16.max(16) as u64) as u32;
                self.gov_x16 =
                    if self.gov_x16 != 0 { ((self.gov_x16 as u64 * 3 + r as u64 + 2) / 4) as u32 } else { r };
            }
        }
        if gpu_us > fit {
            // It (nearly) missed at the governor's clock: step up to Mid first when available, else Top.
            // Never leave a stale low `gov_x16` (e.g. x1.12 from trivial warm-governor frames) below
            // `DOWN_GUESS_X16` after a miss — even on cold or non-render submits — so step-down does not
            // immediately drop back to Governor and ping-pong.
            let guess = DOWN_GUESS_X16.min(self.ratio_x16.max(16));
            if self.gov_x16 != 0 && self.gov_x16 < guess {
                self.gov_x16 = guess;
            }
            self.misses += 1;
            let target = if self.has_mid { Level::Mid } else { Level::Top };
            if (self.level as u8) < (target as u8) {
                self.level = target;
                self.ups += 1;
            }
            self.easy = 0;
            self.mid_easy = 0;
            self.mid_over_fit = 0;
            self.fast_at_top = 0;
            if self.has_mid {
                self.mid_down_need = (self.mid_down_need.max(MID_DOWN_FRAMES) * 2).min(128);
            } else {
                self.down_need = if self.down_need < 64 { self.down_need * 4 } else { 64 };
            }
        }
    }

    /// Consumes a step-down made inside `frame_done` (`Top -> Mid`, `Top -> Governor`, or `Mid -> Governor`) before
    /// the next `frame_start`, returning the `Action` to apply immediately in `fence_retired`.
    pub fn take_step_down_action(&mut self) -> Option<Action> {
        if (self.level as u8) < (self.told as u8) {
            self.told = self.level;
            match self.level {
                Level::Mid => Some(Action::Mid),
                Level::Governor => Some(Action::Governor),
                Level::Top => None,
            }
        } else {
            None
        }
    }

    /// Whether `frame_done` stepped `level` down without `told` being synced yet.
    pub fn take_step_down(&mut self) -> bool {
        self.take_step_down_action().is_some()
    }

    /// While the display is off (`gpu-off-level=1`): drop any held Mid/Top level and record that KGSL is pinned to its
    /// lowest level (`PWR_MIN`), so the first wake frame cancels the constraint even if it arrives inside `idle_us`.
    pub fn display_off(&mut self, now_ns: u64, priority_on: bool) -> (Action, bool) {
        self.touch_hold_until_ns = 0;
        self.anim_hold_until_ns = 0;
        self.easy = 0;
        self.mid_easy = 0;
        self.mid_over_fit = 0;
        self.mid_down_need = MID_DOWN_FRAMES;
        let action = if self.level != Level::Governor || self.told != Level::Governor {
            self.level = Level::Governor;
            self.told = Level::Governor;
            Action::Governor
        } else {
            self.level = Level::Governor;
            Action::None
        };
        if priority_on {
            self.last_bg_min_ns = now_ns;
        }
        (action, priority_on)
    }

    /// Drops any active Mid/Top state immediately on session teardown or display-helper disconnect so the GPU is
    /// never left pinned above Governor.
    pub fn quiesce(&mut self) {
        self.level = Level::Governor;
        self.told = Level::Governor;
        self.easy = 0;
        self.mid_easy = 0;
        self.mid_over_fit = 0;
        self.mid_down_need = MID_DOWN_FRAMES;
        self.fast_at_top = 0;
        self.touch_hold_until_ns = 0;
        self.anim_hold_until_ns = 0;
    }

    /// Whether background contexts get the lowest level now: no counted frame for quiet_us and no active touch hold.
    pub fn background_min(&mut self, now_ns: u64) -> bool {
        if self.mode != Mode::Deadline
            || (self.touch_hold_until_ns != 0 && now_ns < self.touch_hold_until_ns)
            || self.in_anim_hold(now_ns)
            || (self.last_frame_ns != 0 && now_ns - self.last_frame_ns < self.quiet_us as u64 * 1000)
        {
            return false;
        }
        self.last_bg_min_ns = now_ns;
        true
    }

    /// Whether a background context's submission at `now_ns` carries KGSL's lowest level. KGSL's lowest is the whole
    /// GPU's (it holds until it expires unless a faster level comes), so it never applies while:
    /// - another context has GPU work queued (`others_pending`: fences of non-background contexts not yet retired):
    ///   that work would run at the lowest clock too (a widget renderer drawing at a still screen counts no frame for
    ///   the level);
    /// - another process reads this context's surfaces (`shared`): someone waits for this work;
    /// - this context's oldest fence not yet retired was submitted bg_bound_us ago or more (`oldest_ns`, 0: none):
    ///   aging, the work that waited past the bound runs at the governor's clock, so it is done well inside Metal's
    ///   100 ms wait slice.
    ///
    /// Otherwise the screen's stillness decides ([`background_min`](Self::background_min)).
    pub fn lowest_for(&mut self, now_ns: u64, others_pending: u32, shared: bool, oldest_ns: u64) -> bool {
        if self.mode != Mode::Deadline {
            return false;
        }
        if others_pending != 0
            || shared
            || (oldest_ns != 0 && now_ns > oldest_ns && now_ns - oldest_ns >= self.bg_bound_us as u64 * 1000)
        {
            if self.last_frame_ns == 0 || now_ns - self.last_frame_ns >= self.quiet_us as u64 * 1000 {
                self.lowest_refused += 1;
            }
            return false;
        }
        self.background_min(now_ns)
    }
}

#[cfg(test)]
mod tests;
