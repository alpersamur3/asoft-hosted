// SPDX-License-Identifier: MIT
//! Project Treble generic Linux input / evdev capability classifier (`docs/treble.md`).
//!
//! Strictly read-only: reads `/sys/class/input/event0..63/device/{name,properties,capabilities/*}` without opening or
//! grabbing `/dev/input/event*`. Classifies devices purely by Linux capability bitmasks (never hardcoded vendor device
//! names). Any device carrying `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`, or `KEY_POWER` is unconditionally tagged
//! `never_grab = true` so no Treble runner or bridge ever `EVIOCGRAB`s the way back to One UI (`AGENTS.md`).

use std::path::{Path, PathBuf};
use xh_core::evdev::codes::{
    ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_PRESSURE, ABS_PRESSURE, ABS_X, ABS_Y, BTN_STYLUS, BTN_STYLUS2,
    BTN_TOOL_PEN, BTN_TOOL_RUBBER, BTN_TOUCH, EV_FF, INPUT_PROP_DIRECT, KEY_POWER, KEY_VOLUMEDOWN, KEY_VOLUMEUP,
};

/// Maximum `event0..event63` sysfs nodes probed by name.
const MAX_INPUT_EVENTS: u32 = 64;

/// Additional standard Linux `input-event-codes.h` constants used for keyboard and gamepad classification.
const KEY_ENTER: usize = 28;
const KEY_A: usize = 30;
const KEY_Z: usize = 44;
const KEY_SPACE: usize = 57;
const BTN_JOYSTICK: usize = 0x120;
const BTN_GAMEPAD: usize = 0x130; // BTN_SOUTH / BTN_A
const BTN_EAST: usize = 0x131; // BTN_B

fn under_root(root: &Path, rel: &str) -> PathBuf {
    let rel = rel.trim_start_matches('/');
    if root.as_os_str().is_empty() {
        Path::new("/").join(rel)
    } else {
        root.join(rel)
    }
}

fn read_trimmed(path: &Path, max: usize) -> Option<String> {
    let bytes = xh_core::fs::read_bytes(path, max).ok()?;
    let text = String::from_utf8_lossy(&bytes).trim().to_owned();
    (!text.is_empty()).then_some(text)
}

/// Decoded Linux sysfs hex bitmask (`capabilities/{ev,abs,key}` or `properties`).
///
/// Linux's `input_print_bitmap()` writes `unsigned long` words from most-significant (left) to least-significant
/// (right), separated by spaces. `words[0]` here is the least-significant word (bits `0..word_bits`).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SysfsBitmask {
    words: Vec<u64>,
    word_bits: usize,
}

impl SysfsBitmask {
    /// Parses a space-separated Linux sysfs hex bitmask using an explicit `word_bits` (`32` or `64`).
    pub fn parse_with_word_bits(text: &str, word_bits: usize) -> SysfsBitmask {
        let word_bits = if word_bits == 32 { 32 } else { 64 };
        let mut parsed = Vec::new();
        for tok in text.split_whitespace() {
            let clean = tok.strip_prefix("0x").or_else(|| tok.strip_prefix("0X")).unwrap_or(tok);
            let Ok(v) = u64::from_str_radix(clean, 16) else { return SysfsBitmask { words: Vec::new(), word_bits } };
            let masked = if word_bits == 32 { v & 0xffff_ffff } else { v };
            parsed.push(masked);
        }
        // Linux prints MSB word first, LSB word last: reverse so index 0 is bits 0..word_bits.
        parsed.reverse();
        SysfsBitmask { words: parsed, word_bits }
    }

    /// Parses a 64-bit Linux sysfs hex bitmask.
    pub fn parse_64(text: &str) -> SysfsBitmask {
        Self::parse_with_word_bits(text, 64)
    }

    /// Parses a 32-bit Linux sysfs hex bitmask.
    pub fn parse_32(text: &str) -> SysfsBitmask {
        Self::parse_with_word_bits(text, 32)
    }

    /// Auto-detects 32-bit vs 64-bit word width from one mask string and parses it.
    pub fn parse(text: &str) -> SysfsBitmask {
        let inferred = infer_word_bits_from_mask(text, None).unwrap_or(usize::BITS as usize);
        Self::parse_with_word_bits(text, inferred)
    }

    /// Returns true if bit `code` is set in this bitmask.
    pub fn test(&self, code: usize) -> bool {
        if self.word_bits == 0 {
            return false;
        }
        let word_idx = code / self.word_bits;
        let bit_idx = code % self.word_bits;
        self.words.get(word_idx).is_some_and(|w| (w >> bit_idx) & 1 != 0)
    }

    /// Returns true if any bit in `codes` is set.
    pub fn any(&self, codes: &[usize]) -> bool {
        codes.iter().any(|&c| self.test(c))
    }

    pub fn is_empty(&self) -> bool {
        self.words.is_empty() || self.words.iter().all(|&w| w == 0)
    }

    pub fn word_bits(&self) -> usize {
        self.word_bits
    }
}

/// Infers `Some(64)` or `Some(32)` when a sysfs bitmask string unambiguously indicates its kernel word width.
/// `max_words_64` is the maximum possible word count on a 64-bit kernel for that capability (e.g. `1` for `abs`,
/// `12` for `key`, `2` for `ff`).
fn infer_word_bits_from_mask(text: &str, max_words_64: Option<usize>) -> Option<usize> {
    let tokens: Vec<&str> =
        text.split_whitespace().map(|t| t.strip_prefix("0x").or_else(|| tok_strip_upper(t)).unwrap_or(t)).collect();
    if tokens.is_empty() {
        return None;
    }
    // Any token longer than 8 hex digits requires >32 bits -> must be 64-bit.
    if tokens.iter().any(|t| t.len() > 8) {
        return Some(64);
    }
    // More words than the 64-bit kernel can ever emit for this capability -> must be 32-bit.
    if let Some(limit) = max_words_64 {
        if tokens.len() > limit {
            return Some(32);
        }
    }
    // Zero-padded 8-digit non-leading words (e.g. `00000000` or `00000400`) indicate 32-bit formatting.
    if tokens.len() > 1 && tokens[1..].iter().any(|t| t.len() == 8 && t.starts_with('0')) {
        return Some(32);
    }
    None
}

fn tok_strip_upper(t: &str) -> Option<&str> {
    t.strip_prefix("0X")
}

/// Role assigned to a Linux evdev device purely from its capability bitmasks.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum InputRole {
    Touchscreen,
    Stylus,
    SideKeys,
    Keyboard,
    Gamepad,
    Other,
}

impl InputRole {
    pub fn name(self) -> &'static str {
        match self {
            InputRole::Touchscreen => "touchscreen",
            InputRole::Stylus => "stylus",
            InputRole::SideKeys => "side-keys",
            InputRole::Keyboard => "keyboard",
            InputRole::Gamepad => "gamepad",
            InputRole::Other => "other",
        }
    }
}

/// One classified Linux input device from `/sys/class/input/eventN`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InputDevice {
    pub event_num: u32,
    pub dev_path: String,
    pub name: String,
    pub role: InputRole,
    /// Unconditionally `true` whenever the device carries `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`, or `KEY_POWER`.
    pub never_grab: bool,
    pub has_multitouch: bool,
    pub has_pressure: bool,
    pub has_ff: bool,
    pub word_bits: usize,
    pub side_keys: Vec<&'static str>,
}

/// Classifies a single device's decoded capability masks into `(InputRole, never_grab, side_keys)`.
pub fn classify_capabilities(
    ev: &SysfsBitmask,
    abs: &SysfsBitmask,
    key: &SysfsBitmask,
    props: &SysfsBitmask,
) -> (InputRole, bool, Vec<&'static str>) {
    let mut side_keys = Vec::new();
    if key.test(usize::from(KEY_VOLUMEUP)) {
        side_keys.push("KEY_VOLUMEUP");
    }
    if key.test(usize::from(KEY_VOLUMEDOWN)) {
        side_keys.push("KEY_VOLUMEDOWN");
    }
    if key.test(usize::from(KEY_POWER)) {
        side_keys.push("KEY_POWER");
    }
    let never_grab = !side_keys.is_empty();

    let has_stylus_key = key.any(&[
        usize::from(BTN_TOOL_PEN),
        usize::from(BTN_TOOL_RUBBER),
        usize::from(BTN_STYLUS),
        usize::from(BTN_STYLUS2),
    ]);
    let has_stylus_axis = abs.any(&[
        usize::from(ABS_PRESSURE),
        usize::from(ABS_MT_PRESSURE),
        usize::from(ABS_X),
        usize::from(ABS_MT_POSITION_X),
    ]);
    if has_stylus_key && has_stylus_axis && !never_grab {
        return (InputRole::Stylus, false, side_keys);
    }

    let has_direct = props.test(usize::from(INPUT_PROP_DIRECT));
    let has_mt_xy = abs.test(usize::from(ABS_MT_POSITION_X)) && abs.test(usize::from(ABS_MT_POSITION_Y));
    let has_single_xy = abs.test(usize::from(ABS_X)) && abs.test(usize::from(ABS_Y));
    // Direct touchscreens that also advertise KEY_POWER for double-tap-to-wake (e.g. FocalTech fts_ts on Mi A3)
    // stay classified as Touchscreen while keeping never_grab=true so no bridge ever EVIOCGRABs a power-key node.
    if has_direct && key.test(usize::from(BTN_TOUCH)) && (has_mt_xy || has_single_xy) {
        return (InputRole::Touchscreen, never_grab, side_keys);
    }

    if never_grab {
        // Safety invariant: any non-touchscreen device carrying side/power keys is SideKeys with never_grab=true
        // so no Treble stylus/keyboard bridge ever grabs the way back to One UI.
        return (InputRole::SideKeys, true, side_keys);
    }

    if key.test(BTN_GAMEPAD) || key.test(BTN_JOYSTICK) || key.test(BTN_EAST) {
        return (InputRole::Gamepad, false, side_keys);
    }

    if key.test(KEY_ENTER) && key.test(KEY_SPACE) && key.test(KEY_A) && key.test(KEY_Z) {
        return (InputRole::Keyboard, false, side_keys);
    }

    // Also tolerate EV_FF-only or misc devices cleanly as Other.
    let _ = ev;
    (InputRole::Other, false, side_keys)
}

/// Complete read-only inventory of classified Linux input devices under `/sys/class/input/event0..63`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct InputInventory {
    pub devices: Vec<InputDevice>,
}

impl InputInventory {
    /// Probes `/sys/class/input/event0..63/device` under `root` (auto-detecting 32-bit vs 64-bit bitmasks).
    pub fn probe_in(root: &Path) -> InputInventory {
        Self::probe_in_with_word_bits(root, None)
    }

    /// Probes `/sys/class/input/event0..63/device` under `root` with an optional forced bitmask word width (`32` or `64`).
    pub fn probe_in_with_word_bits(root: &Path, forced_word_bits: Option<usize>) -> InputInventory {
        let mut devices = Vec::new();
        for idx in 0..MAX_INPUT_EVENTS {
            let dev_dir = under_root(root, &format!("sys/class/input/event{idx}/device"));
            if !dev_dir.exists() {
                continue;
            }
            let name = read_trimmed(&dev_dir.join("name"), 255).unwrap_or_default();
            let ev_raw = read_trimmed(&dev_dir.join("capabilities/ev"), 255).unwrap_or_default();
            let abs_raw = read_trimmed(&dev_dir.join("capabilities/abs"), 255).unwrap_or_default();
            let key_raw = read_trimmed(&dev_dir.join("capabilities/key"), 1023).unwrap_or_default();
            let props_raw = read_trimmed(&dev_dir.join("properties"), 255).unwrap_or_default();

            if name.is_empty() && ev_raw.is_empty() && abs_raw.is_empty() && key_raw.is_empty() && props_raw.is_empty()
            {
                continue;
            }

            let word_bits = forced_word_bits
                .or_else(|| infer_word_bits_from_mask(&key_raw, Some(12)))
                .or_else(|| infer_word_bits_from_mask(&abs_raw, Some(1)))
                .or_else(|| infer_word_bits_from_mask(&ev_raw, Some(1)))
                .or_else(|| infer_word_bits_from_mask(&props_raw, Some(1)))
                .unwrap_or(usize::BITS as usize);

            let ev = SysfsBitmask::parse_with_word_bits(&ev_raw, word_bits);
            let abs = SysfsBitmask::parse_with_word_bits(&abs_raw, word_bits);
            let key = SysfsBitmask::parse_with_word_bits(&key_raw, word_bits);
            let props = SysfsBitmask::parse_with_word_bits(&props_raw, word_bits);

            let (role, never_grab, side_keys) = classify_capabilities(&ev, &abs, &key, &props);
            let has_multitouch = abs.test(usize::from(ABS_MT_POSITION_X)) && abs.test(usize::from(ABS_MT_POSITION_Y));
            let has_pressure = abs.test(usize::from(ABS_PRESSURE)) || abs.test(usize::from(ABS_MT_PRESSURE));
            let has_ff = ev.test(usize::from(EV_FF));

            devices.push(InputDevice {
                event_num: idx,
                dev_path: format!("/dev/input/event{idx}"),
                name,
                role,
                never_grab,
                has_multitouch,
                has_pressure,
                has_ff,
                word_bits,
                side_keys,
            });
        }
        InputInventory { devices }
    }

    /// Probes the live host `/sys/class/input/event0..63` (strictly read-only).
    pub fn probe() -> InputInventory {
        Self::probe_in(Path::new("/"))
    }

    pub fn touchscreens(&self) -> Vec<&InputDevice> {
        self.devices.iter().filter(|d| d.role == InputRole::Touchscreen).collect()
    }

    pub fn styluses(&self) -> Vec<&InputDevice> {
        self.devices.iter().filter(|d| d.role == InputRole::Stylus).collect()
    }

    pub fn side_key_devices(&self) -> Vec<&InputDevice> {
        self.devices.iter().filter(|d| d.role == InputRole::SideKeys || d.never_grab).collect()
    }

    pub fn ff_devices(&self) -> Vec<&InputDevice> {
        self.devices.iter().filter(|d| d.has_ff).collect()
    }

    /// Concise single-line summary of classified input devices.
    pub fn summary_line(&self) -> String {
        let touch = self.touchscreens().len();
        let stylus = self.styluses().len();
        let side = self.side_key_devices().len();
        let kb = self.devices.iter().filter(|d| d.role == InputRole::Keyboard).count();
        let pad = self.devices.iter().filter(|d| d.role == InputRole::Gamepad).count();
        let ff = self.ff_devices().len();
        format!(
            "{} device(s) (touch={touch}, stylus={stylus}, side_keys={side} [never_grab], keyboard={kb}, gamepad={pad}, ff={ff})",
            self.devices.len()
        )
    }

    /// Multi-line report for `bridgectl treble`, explicitly flagging `[never_grab]` on side-key devices.
    pub fn format_report(&self) -> String {
        let mut out = String::new();
        out += &format!("input: {}\n", self.summary_line());
        for d in &self.devices {
            let mut flags = Vec::new();
            if d.never_grab {
                flags.push("never_grab".to_owned());
            }
            if d.has_multitouch {
                flags.push("mt".to_owned());
            }
            if d.has_pressure {
                flags.push("pressure".to_owned());
            }
            if d.has_ff {
                flags.push("ff".to_owned());
            }
            if !d.side_keys.is_empty() {
                flags.push(format!("keys={}", d.side_keys.join("+")));
            }
            let flag_str = if flags.is_empty() { String::new() } else { format!(" [{}]", flags.join(", ")) };
            out += &format!("  {:<18} {:<11} \"{}\"{flag_str}\n", d.dev_path, d.role.name(), d.name);
        }
        out
    }
}
