// SPDX-License-Identifier: MIT
//! The haptics bridge (C: haptics/haptic.c): iOS vibration requests onto the Galaxy S24 Ultra's actuator.
//!
//! The actuator is an LRA driven by a Cirrus CS40L26A (I2C 0x40) under Samsung's sec_vibrator_inputff:
//! /dev/input/event8 "sec_vibrator_inputff", EV_FF bits FF_PERIODIC, FF_SINE, FF_CUSTOM, FF_GAIN and no FF_RUMBLE
//! (read on the owner's phone; docs/hardware.md). The driver's FF_SINE path programs the chip's buzz generator: period
//! 4..10 ms (100..250 Hz), magnitude 0..255, length in ms (cs40l26_sine_upload, drivers/vibrator/cs/cs40l26/cs40l26.c in
//! Samsung's kernel source). FF_GAIN takes 0..10000 (Samsung's intensity scale, gain / 100 = percent).
//!
//! One effect is kept and updated for every request. A worker thread does the ioctls (each is I2C traffic), so a
//! request from a vCPU never waits; the newest request wins.
//!
//! Two backends (hw-backend-haptics): samsung, the evdev device above (unchanged); treble, the vibrator HAL
//! android.hardware.vibrator.IVibrator/default through servicemanager: on(ms), setAmplitude (when the HAL has amplitude
//! control), off(). The same worker, mapping and counters drive both.

use crate::hw::{self, Backend, Bridge};
use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::atomic::{AtomicI8, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, OnceLock, PoisonError};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};
use xh_core::evdev::{self, codes::*, FfEffect, InputEvent};
use xh_core::sys::strerror;

pub const PERIOD_MIN_MS: u32 = 4; // CS40L26_BUZZGEN_PER_MIN
pub const PERIOD_MAX_MS: u32 = 10; // CS40L26_BUZZGEN_PER_MAX
/// 166 Hz: a guess at the LRA's resonance until f0 is read on the phone (attribute f0_measured of the class
/// sec_vib_inputff); whole milliseconds only.
pub const RESONANCE_MS: u32 = 6;
pub const LEVEL_MAX: u32 = 255; // CS40L26_BUZZGEN_LEVEL_MAX
/// Below this an LRA does not move enough to feel.
pub const LEVEL_FLOOR: u32 = 40;
pub const LENGTH_MAX_MS: u32 = 10000;

/// The mapping: iOS intensity (0..1000) and frequency (0 = resonance) to the effect's period (ms) and magnitude.
pub fn map(intensity: u32, frequency_hz: u32) -> (u32, u32) {
    let intensity = intensity.min(1000);
    let period = (1000 + frequency_hz / 2).checked_div(frequency_hz).unwrap_or(RESONANCE_MS);
    let period = period.clamp(PERIOD_MIN_MS, PERIOD_MAX_MS);
    // Any intensity above zero is felt: the floor up to full scale, linear.
    let magnitude = if intensity != 0 { LEVEL_FLOOR + (LEVEL_MAX - LEVEL_FLOOR) * intensity / 1000 } else { 0 };
    (period, magnitude)
}

/// An explicit semantic impact (one single tap, not a 20/50 ms fragment of a long vibration). Only offered after
/// opt-in and a successful native HAL preset inventory; LIGHT/MEDIUM mappings are experimental, only HEAVY has a
/// tactile S26 acceptance.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Impact {
    Light = 1,
    Medium = 2,
    Heavy = 3,
}

impl Impact {
    pub fn from_kind(kind: u32) -> Option<Impact> {
        match kind {
            1 => Some(Impact::Light),
            2 => Some(Impact::Medium),
            3 => Some(Impact::Heavy),
            _ => None,
        }
    }
}

/// A positive errno.
pub type Errno = i32;

/// What drives the actuator. Every call runs on the bridge's worker thread; dropping it closes it.
pub trait HapticBackend: Send {
    /// Uploads (or updates, `id` >= 0) the one effect: a sine of `period_ms` and `magnitude` (0..255) for `length_ms`.
    /// The effect id.
    fn upload(&mut self, id: i32, length_ms: u32, period_ms: u32, magnitude: u32) -> Result<i32, Errno>;
    fn play(&mut self, id: i32, on: bool) -> Result<(), Errno>;
    /// 0..10000 (Samsung's scale). Default: nothing to set.
    fn gain(&mut self, _gain: u32) -> Result<(), Errno> {
        Ok(())
    }
    /// Whether [`HapticBackend::impact`] does anything.
    fn has_impact(&self) -> bool {
        false
    }
    /// An EXPLICIT single impact: its duration_ms (1..1000).
    fn impact(&mut self, _kind: Impact) -> Result<u32, Errno> {
        Err(libc::EOPNOTSUPP)
    }
}

/// What reached this side: requests from the guest (vibrate, stop, and those a newer one replaced before the worker
/// started them) and what the device then did.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HapticStats {
    pub vib: u64,
    pub stop: u64,
    pub replaced: u64,
    pub played: u64,
    pub stopped: u64,
    pub failed: u64,
    pub impacts: u64,
}

// Native impacts (docs/hardware.md 5): -1, ONEIOS_HAPTIC_NATIVE_IMPACTS decides (bridgectl, a manual run); 0 or 1,
// xnuhost's haptics-native-impacts setting does (set_native_impacts, before the bridge opens: no setenv in xnuhost).
static NATIVE_IMPACTS: AtomicI8 = AtomicI8::new(-1);

/// The most ONEIOS_HAPTIC_MIN_INTENSITY may say (the full scale of a request's intensity).
pub const MIN_INTENSITY_MAX: u32 = 1000;

/// ONEIOS_HAPTIC_MIN_INTENSITY's value: unset, empty, not a number or <= 0 is 0 (off: every request is played, the
/// default on every phone); above 1000 is 1000. Port of YumikoHayamato/OneiOS 6b1b1976 (haptic.c), off by default.
pub(crate) fn parse_min_intensity(value: Option<&str>) -> u32 {
    match value.map(str::trim).filter(|v| !v.is_empty()).and_then(|v| v.parse::<i64>().ok()) {
        Some(v) => v.clamp(0, i64::from(MIN_INTENSITY_MAX)) as u32,
        None => 0,
    }
}

/// The intensity floor, read once from ONEIOS_HAPTIC_MIN_INTENSITY (docs/hardware.md 5, "Intensity floor").
fn min_intensity() -> u32 {
    static MIN: OnceLock<u32> = OnceLock::new();
    *MIN.get_or_init(|| {
        let min = parse_min_intensity(std::env::var("ONEIOS_HAPTIC_MIN_INTENSITY").ok().as_deref());
        if min != 0 {
            crate::br_info!(
                "haptics: requests weaker than {min} of {MIN_INTENSITY_MAX} are not played (ONEIOS_HAPTIC_MIN_INTENSITY)"
            );
        }
        min
    })
}

/// Whether a vibrate request of `on_ms` at `intensity` is dropped by the floor `min` (0 = off). A stop (on_ms 0 or
/// intensity 0) always passes.
pub(crate) fn under_floor(min: u32, on_ms: u32, intensity: u32) -> bool {
    min != 0 && on_ms != 0 && intensity != 0 && intensity < min
}

/// Whether a bridge opened after this asks for native impacts: Some (xnuhost's haptics-native-impacts), or None (the
/// default): the environment's ONEIOS_HAPTIC_NATIVE_IMPACTS=1 decides, as for bridgectl.
pub fn set_native_impacts(on: Option<bool>) {
    NATIVE_IMPACTS.store(on.map_or(-1, i8::from), Ordering::Release);
}

pub(crate) fn native_impacts_wanted() -> bool {
    match NATIVE_IMPACTS.load(Ordering::Acquire) {
        -1 => std::env::var("ONEIOS_HAPTIC_NATIVE_IMPACTS").is_ok_and(|v| v == "1"),
        set => set == 1,
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Request {
    Vib,
    Stop,
    Impact,
}

struct State {
    quit: bool,
    pending: bool,
    busy: bool,
    on_ms: u32,
    intensity: u32,
    frequency_hz: u32,
    impact_kind: u32,
    request: Request,
    stats: HapticStats,
}

struct Shared {
    state: Mutex<State>,
    wake: Condvar,
    idle: Condvar,
    /// what plays: the device node, or "the stand-in actuator"
    name: String,
    /// HAL preset inventory + explicit opt-in
    impact_enabled: bool,
}

impl Shared {
    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn report(&self) {
        let s = self.lock().stats;
        crate::br_info!(
            "haptics: counters: {} requests from the guest ({} vibrate, {} stop; {} replaced before they started), {} \
             effects played, {} stopped, {} failed on {} ({} discrete impacts)",
            s.vib + s.stop + s.impacts,
            s.vib,
            s.stop,
            s.replaced,
            s.played,
            s.stopped,
            s.failed,
            self.name,
            s.impacts
        );
    }
}

/// The worker's own state: the device's side.
struct Device {
    backend: Box<dyn HapticBackend>,
    /// -1 until the first upload
    effect: i32,
    playing: bool,
    active: Option<Request>,
    /// bound off(): never cancel an already-finished native tick
    impact_until: Instant,
    failures: u32,
}

impl Device {
    fn effect_id(&self) -> i32 {
        self.effect.max(0)
    }

    /// Stops what plays; Ok(true) when the device was told.
    fn stop(&mut self) -> Result<bool, Errno> {
        self.backend.play(self.effect_id(), false)?;
        self.playing = false;
        self.active = None;
        Ok(true)
    }
}

fn worker(shared: Arc<Shared>, mut dev: Device) {
    let mut st = shared.lock();
    loop {
        while !st.pending && !st.quit {
            st.busy = false;
            shared.idle.notify_all();
            st = shared.wake.wait(st).unwrap_or_else(PoisonError::into_inner);
        }
        if st.quit && !st.pending {
            break;
        }
        let (on_ms, intensity, frequency, request, kind) =
            (st.on_ms, st.intensity, st.frequency_hz, st.request, st.impact_kind);
        st.pending = false;
        st.busy = true;
        drop(st);

        let (period, magnitude) = map(intensity, frequency);
        let mut duration = 0;
        let mut step = "stop";
        let mut effect_id = dev.effect;
        let (mut played, mut stopped) = (false, false);
        // HAL preset effects finish by themselves. A later guest STOP must never issue off() after the vendor's
        // reported duration, because One UI could already be playing a different vibration.
        if dev.playing && dev.active == Some(Request::Impact) && Instant::now() >= dev.impact_until {
            dev.playing = false;
            dev.active = None;
        }
        let length = on_ms.min(LENGTH_MAX_MS);
        let rc: Result<(), Errno> = if request == Request::Stop
            || (request == Request::Vib && (on_ms == 0 || magnitude == 0))
        {
            let rc =
                if dev.playing { dev.backend.play(dev.effect_id(), false).map(|()| stopped = true) } else { Ok(()) };
            dev.playing = false;
            dev.active = None;
            rc
        } else if request == Request::Impact {
            step = "native impact";
            (|| {
                let kind = Impact::from_kind(kind).filter(|_| shared.impact_enabled && dev.backend.has_impact());
                let kind = kind.ok_or(libc::EOPNOTSUPP)?;
                // A continuous buzz is explicitly stopped before the new discrete tap.
                if dev.playing && dev.active == Some(Request::Vib) {
                    stopped = dev.stop()?;
                }
                duration = dev.backend.impact(kind)?;
                if !(1..=1000).contains(&duration) {
                    return Err(libc::EPROTO);
                }
                dev.playing = true;
                played = true;
                dev.active = Some(Request::Impact);
                dev.impact_until = Instant::now() + Duration::from_millis(duration.into());
                Ok(())
            })()
        } else {
            step = "effect upload";
            (|| {
                // Switching from a currently running preset back to a continuous waveform cancels that preset;
                // otherwise no spurious off() call.
                if dev.playing && dev.active == Some(Request::Impact) {
                    stopped = dev.stop()?;
                }
                let id = dev.backend.upload(dev.effect, length, period, magnitude)?;
                dev.effect = id;
                effect_id = id;
                step = "effect play";
                let rc = dev.backend.play(id, true);
                dev.playing = rc.is_ok();
                played = dev.playing;
                dev.active = played.then_some(Request::Vib);
                rc
            })()
        };
        if let Err(e) = rc {
            if dev.failures < 8 {
                crate::br_error!(
                    "haptics: {step} failed: {} ({on_ms} ms, intensity {intensity}, impact {kind}, period {period} ms, \
                     level {magnitude}, effect id {effect_id})",
                    strerror(e)
                );
            }
            dev.failures += 1;
        }
        let n = {
            let mut st = shared.lock();
            st.stats.played += u64::from(played);
            st.stats.stopped += u64::from(stopped);
            st.stats.failed += u64::from(rc.is_err());
            st.stats.played
        };
        let notable = n <= 8 || n.is_power_of_two();
        if played && notable {
            if request == Request::Impact {
                crate::br_info!(
                    "haptics: native impact {kind} played on {}: HAL duration {duration} ms (effect {n})",
                    shared.name
                );
            } else {
                crate::br_info!(
                    "haptics: effect {n} played on {}: {length} ms, period {period} ms, level {magnitude} (intensity \
                     {intensity}, {frequency} Hz asked)",
                    shared.name
                );
            }
        }
        if played && n > 8 && n.is_power_of_two() {
            shared.report();
        }
        st = shared.lock();
    }
    st.busy = false;
    shared.idle.notify_all();
    drop(st);
    drop(dev); // the backend closes (the evdev device's effects are erased, the HAL's off() when it is owed)
}

/// The haptic bridge: a worker over one backend. Dropping it logs the counter line and stops the motor.
pub struct Haptic {
    shared: Arc<Shared>,
    thread: Mutex<Option<JoinHandle<()>>>,
    /// The intensity floor (ONEIOS_HAPTIC_MIN_INTENSITY, 0 = off): weaker vibrate requests are not played.
    min_intensity: AtomicU32,
    /// Vibrate requests dropped under the floor (logged on each power of two).
    under_floor: AtomicU64,
}

impl std::fmt::Debug for Haptic {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Haptic").field("name", &self.shared.name).finish_non_exhaustive()
    }
}

impl Haptic {
    /// The bridge on a caller's backend (tests, another actuator). Custom/fake backends opt in to impacts explicitly
    /// (ONEIOS_HAPTIC_NATIVE_IMPACTS or set_native_impacts); None when the worker cannot start.
    pub fn open_backend(backend: Box<dyn HapticBackend>) -> Option<Haptic> {
        let impacts = backend.has_impact() && native_impacts_wanted();
        Haptic::start(backend, "the back end", impacts)
    }

    fn start(mut backend: Box<dyn HapticBackend>, name: &str, impact_enabled: bool) -> Option<Haptic> {
        if let Err(e) = backend.gain(10000) {
            crate::br_error!("haptics: initial gain setting failed: {}", strerror(e));
        }
        let shared = Arc::new(Shared {
            state: Mutex::new(State {
                quit: false,
                pending: false,
                busy: false,
                on_ms: 0,
                intensity: 0,
                frequency_hz: 0,
                impact_kind: 0,
                request: Request::Stop,
                stats: HapticStats::default(),
            }),
            wake: Condvar::new(),
            idle: Condvar::new(),
            name: name.to_owned(),
            impact_enabled,
        });
        let dev =
            Device { backend, effect: -1, playing: false, active: None, impact_until: Instant::now(), failures: 0 };
        let for_worker = Arc::clone(&shared);
        let thread = std::thread::Builder::new().name("haptics".into()).spawn(move || worker(for_worker, dev)).ok()?;
        Some(Haptic {
            shared,
            thread: Mutex::new(Some(thread)),
            min_intensity: AtomicU32::new(min_intensity()),
            under_floor: AtomicU64::new(0),
        })
    }

    /// Finds the force-feedback device under `dev_dir` (None: /dev/input) and starts the worker; the backend as
    /// hw-backend-haptics says. None when there is none or it cannot be opened (the reason is logged).
    pub fn open(dev_dir: Option<&str>) -> Option<Haptic> {
        Haptic::open_as(dev_dir, Backend::Unset, None)
    }

    /// The same with the backend chosen (Samsung: the evdev device; Treble: the vibrator HAL on `binder`, None:
    /// ONEIOS_BINDER or /dev/binder; Unset: hw-backend-haptics).
    pub fn open_as(dev_dir: Option<&str>, backend: Backend, binder: Option<&str>) -> Option<Haptic> {
        if hw::select(Bridge::Haptics, backend) == Backend::Treble {
            match super::vibrator::open_hal(binder) {
                Ok(h) => return Some(h),
                Err(why) if !hw::missing(Bridge::Haptics, &why) => return None,
                Err(_) => {}
            }
        }
        open_evdev(dev_dir)
    }

    /// The stand-in actuator (haptics=sim, a PC boot): every request is taken and counted, nothing vibrates.
    pub fn open_sim() -> Option<Haptic> {
        let h = Haptic::start(Box::new(SimBackend), "the stand-in actuator", false)?;
        crate::br_info!(
            "haptics: on: a stand-in actuator (haptics=sim): requests are counted and logged, nothing vibrates"
        );
        Some(h)
    }

    /// A backend's bridge with its name and impact choice (the vibrator HAL's open).
    pub(crate) fn open_named(backend: Box<dyn HapticBackend>, name: &str, impact_enabled: bool) -> Option<Haptic> {
        Haptic::start(backend, name, impact_enabled)
    }

    fn ask(&self, set: impl FnOnce(&mut State)) {
        let mut st = self.shared.lock();
        if st.pending {
            st.stats.replaced += 1; // the newest wins: the one not started is never played
        }
        set(&mut st);
        if !st.quit {
            // after shutdown: counted, not played (no worker takes it)
            st.pending = true;
            self.shared.wake.notify_one();
        }
    }

    /// Vibrate from now for on_ms (0 = stop) at intensity 0..1000 and frequency_hz (0 = resonance). Never blocks: the
    /// newest request replaces one that has not started.
    pub fn vib(&self, on_ms: u32, intensity: u32, frequency_hz: u32) {
        let min = self.min_intensity.load(Ordering::Relaxed);
        if under_floor(min, on_ms, intensity) {
            // Counted as a vibrate request, never queued: the worker is not woken and a pending request stays.
            self.shared.lock().stats.vib += 1;
            let n = self.under_floor.fetch_add(1, Ordering::Relaxed) + 1;
            if n.is_power_of_two() {
                crate::br_info!(
                    "haptics: {n} request(s) under the floor not played (the last: {on_ms} ms, intensity {intensity} of \
                     {MIN_INTENSITY_MAX}, floor {min})"
                );
            }
            return;
        }
        self.ask(|st| {
            if on_ms != 0 {
                st.stats.vib += 1;
            } else {
                st.stats.stop += 1;
            }
            (st.on_ms, st.intensity, st.frequency_hz) = (on_ms, intensity, frequency_hz);
            st.request = if on_ms != 0 && intensity != 0 { Request::Vib } else { Request::Stop };
        });
    }

    pub fn stop(&self) {
        self.vib(0, 0, 0);
    }

    /// Vibrate requests dropped so far by the intensity floor (ONEIOS_HAPTIC_MIN_INTENSITY).
    pub fn under_floor_count(&self) -> u64 {
        self.under_floor.load(Ordering::Relaxed)
    }

    #[cfg(test)]
    fn set_min_intensity(&self, min: u32) {
        self.min_intensity.store(min.min(MIN_INTENSITY_MAX), Ordering::Relaxed);
    }

    pub fn impacts_available(&self) -> bool {
        self.shared.impact_enabled
    }

    /// An explicit semantic impact (1 light, 2 medium, 3 heavy) on the same queue as vib and stop. Err(EOPNOTSUPP)
    /// when impacts are not offered or the kind is not one.
    pub fn impact(&self, kind: u32) -> Result<(), Errno> {
        if !self.impacts_available() || Impact::from_kind(kind).is_none() {
            return Err(libc::EOPNOTSUPP);
        }
        self.ask(|st| {
            st.stats.impacts += 1;
            st.impact_kind = kind;
            st.on_ms = 0;
            st.request = Request::Impact;
        });
        Ok(())
    }

    /// Waits until the worker has carried out everything asked so far (tests, shutdown).
    pub fn flush(&self) {
        let mut st = self.shared.lock();
        while st.pending || st.busy {
            st = self.shared.idle.wait(st).unwrap_or_else(PoisonError::into_inner);
        }
    }

    pub fn stats(&self) -> HapticStats {
        self.shared.lock().stats
    }

    /// Logs the "haptics: counters:" line.
    pub fn report(&self) {
        self.shared.report();
    }

    /// What plays: the device node, "the vibrator HAL", "the stand-in actuator", "the back end".
    pub fn name(&self) -> &str {
        &self.shared.name
    }
}

impl Haptic {
    /// What dropping it does, through a shared reference and once: the counter line, the motor stopped, the worker
    /// ended and the backend closed (the vibrator HAL's off() when it is owed). For xnuhost's stop, which ends the
    /// process without dropping the bridge device that holds this (C: br_haptic_close). Requests after it are counted
    /// and not played.
    pub fn shutdown(&self) {
        let Some(t) = self.thread.lock().unwrap_or_else(PoisonError::into_inner).take() else { return };
        self.report(); // the session's figures, before the closing stop counts as one
        self.stop(); // the motor never outlives the bridge
        {
            let mut st = self.shared.lock();
            st.quit = true;
            self.shared.wake.notify_one();
        }
        let _ = t.join();
    }
}

impl Drop for Haptic {
    fn drop(&mut self) {
        self.shutdown();
    }
}

// ---- the stand-in actuator (haptics=sim: a PC boot, which has no vibrator) --------------------------------
// It takes every upload and play like the evdev device and keeps nothing but the counters, so the guest's whole path
// (its Actuator device, oneios_haptic.c, the bridge channel) runs and the log shows what would have played.
struct SimBackend;

impl HapticBackend for SimBackend {
    fn upload(&mut self, id: i32, _length_ms: u32, _period_ms: u32, _magnitude: u32) -> Result<i32, Errno> {
        Ok(id.max(0))
    }
    fn play(&mut self, _id: i32, _on: bool) -> Result<(), Errno> {
        Ok(())
    }
}

// ---- the evdev force-feedback back end ----------------------------------------------------------
fn open_rw(path: &str) -> Result<OwnedFd, Errno> {
    std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(path)
        .map(OwnedFd::from)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))
}

fn has_periodic(fd: &OwnedFd) -> bool {
    let mut bits = [0u8; FF_MAX / 8 + 1];
    evdev::bits(fd.as_raw_fd(), EV_FF, &mut bits)
        && evdev::bit(&bits, FF_PERIODIC.into())
        && evdev::bit(&bits, FF_SINE.into())
}

fn device_name(fd: &OwnedFd) -> String {
    evdev::name(fd.as_raw_fd(), 80).unwrap_or_default()
}

/// The evdev backend's device search: the node path of the first device whose EV_FF bits have FF_PERIODIC and
/// FF_SINE, Samsung's sec_vibrator_inputff first.
pub fn find(dev_dir: Option<&str>) -> Option<String> {
    let dev_dir = dev_dir.unwrap_or("/dev/input");
    let mut best = None;
    for entry in std::fs::read_dir(dev_dir).ok()?.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if !name.starts_with("event") {
            continue;
        }
        let node = format!("{dev_dir}/{name}");
        let Ok(fd) = open_rw(&node) else { continue };
        if !has_periodic(&fd) {
            continue;
        }
        // Samsung's wrapper first; any other periodic device otherwise.
        if device_name(&fd) == "sec_vibrator_inputff" {
            return Some(node);
        }
        best.get_or_insert(node);
    }
    best
}

struct EvdevBackend {
    fd: OwnedFd, // closing it erases the file's effects
}

impl EvdevBackend {
    fn event(&self, code: u16, value: i32) -> Result<(), Errno> {
        let ev = InputEvent { kind: EV_FF, code, value, ..InputEvent::default() };
        evdev::write(self.fd.as_raw_fd(), &ev).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))
    }
}

impl HapticBackend for EvdevBackend {
    fn upload(&mut self, id: i32, length_ms: u32, period_ms: u32, magnitude: u32) -> Result<i32, Errno> {
        let mut effect = FfEffect {
            kind: FF_PERIODIC,
            id: id as i16,
            replay_length: length_ms as u16,
            waveform: FF_SINE,
            period: period_ms as u16,
            magnitude: magnitude as i16,
            ..FfEffect::default()
        };
        evdev::upload(self.fd.as_raw_fd(), &mut effect).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
        Ok(effect.id.into())
    }
    fn play(&mut self, id: i32, on: bool) -> Result<(), Errno> {
        self.event(id as u16, i32::from(on))
    }
    fn gain(&mut self, gain: u32) -> Result<(), Errno> {
        self.event(FF_GAIN, gain as i32)
    }
}

fn open_evdev(dev_dir: Option<&str>) -> Option<Haptic> {
    let Some(node) = find(dev_dir) else {
        crate::br_error!(
            "haptics: off: no force-feedback device with FF_PERIODIC + FF_SINE under {}",
            dev_dir.unwrap_or("/dev/input")
        );
        return None;
    };
    let fd = match open_rw(&node) {
        Ok(fd) => fd,
        Err(e) => {
            crate::br_error!("haptics: off: {node}: {}", strerror(e));
            return None;
        }
    };
    let h = Haptic::start(Box::new(EvdevBackend { fd }), &node, false)?;
    crate::br_info!(
        "haptics: on: {node} (sine effects, period {PERIOD_MIN_MS}..{PERIOD_MAX_MS} ms, level {LEVEL_FLOOR}..{LEVEL_MAX})"
    );
    Some(h)
}

#[cfg(test)]
pub(crate) fn ff_effect_size() -> usize {
    std::mem::size_of::<FfEffect>()
}

#[cfg(test)]
mod floor_tests {
    use super::*;

    #[test]
    fn parse_min_intensity_defaults_and_clamps() {
        assert_eq!(parse_min_intensity(None), 0); // unset: off, every request played
        assert_eq!(parse_min_intensity(Some("")), 0);
        assert_eq!(parse_min_intensity(Some("0")), 0);
        assert_eq!(parse_min_intensity(Some("abc")), 0);
        assert_eq!(parse_min_intensity(Some("150")), 150);
        assert_eq!(parse_min_intensity(Some(" 150\n")), 150);
        assert_eq!(parse_min_intensity(Some("-5")), 0);
        assert_eq!(parse_min_intensity(Some("1000")), 1000);
        assert_eq!(parse_min_intensity(Some("5000")), 1000);
        assert_eq!(parse_min_intensity(Some("99999999999999999999")), 0); // not an i64: off
    }

    #[test]
    fn under_floor_rule() {
        // The default 0 passes every intensity.
        assert!((0..=1000).all(|i| !under_floor(0, 20, i)));
        // A floor of 150: below is dropped, 150 and up is played, stops always pass.
        assert!(under_floor(150, 20, 1) && under_floor(150, 20, 149));
        assert!(!under_floor(150, 20, 150) && !under_floor(150, 20, 1000));
        assert!(!under_floor(150, 0, 100) && !under_floor(150, 20, 0));
    }

    #[test]
    fn floor_drops_weak_requests() {
        let h = Haptic::open_sim().unwrap();
        h.set_min_intensity(0);
        h.vib(20, 10, 0); // the default: played
        h.flush();
        assert_eq!((h.stats().played, h.under_floor_count()), (1, 0));
        h.set_min_intensity(150);
        for _ in 0..5 {
            h.vib(20, 120, 0); // a UIKit tick: dropped, never queued
        }
        h.flush();
        let st = h.stats();
        assert_eq!((st.vib, st.played, st.replaced, h.under_floor_count()), (6, 1, 0, 5));
        h.vib(20, 150, 0); // at the floor: played
        h.flush();
        assert_eq!(h.stats().played, 2);
        h.stop(); // a stop passes the floor
        h.flush();
        assert_eq!(h.stats().stop, 1);
    }
}
