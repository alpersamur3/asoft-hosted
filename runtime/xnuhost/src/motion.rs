// SPDX-License-Identifier: MIT
//! The guest's motion device (sensors=auto|ssc, docs/booter.md "Sensors"): a virtio-input device "OneiOS motion
//! sensors" with INPUT_PROP_ACCELEROMETER, the device UniXNU-droidvm's DroidVMVirtioInput.c takes as motion sensors
//! (crosvm's `--input motion` on the iPadOS 27 board). The guest publishes it as an iPhone's SPU accelerometer,
//! gyroscope, device orientation and compass (kernel/patches/oneios-hosted/hid, oneios-motion=MASK).
//!
//! Axes: ABS_X/Y/Z the gravity vector, 256 per g; ABS_RX/RY/RZ the angular velocity, 16 per degree per second;
//! ABS_HAT0X/HAT0Y/HAT1X the magnetic field, 16 per microtesla (only with a magnetometer). The samples come from the
//! sensor hub (onebridges::sensors), one frame per accelerometer sample.

use std::sync::atomic::{AtomicU64, Ordering};

use onebridges::sensors::{self, Motion};
use xh_core::virtio::Virtio;

use crate::virtio_input::{self, Input, InputDev};

const EV_SYN: u16 = 0;
const EV_ABS: u16 = 3;
const SYN_REPORT: u16 = 0;
const INPUT_PROP_ACCELEROMETER: u8 = 1 << 6;
/// ABS_X..ABS_RZ, then ABS_HAT0X, ABS_HAT0Y, ABS_HAT1X: the order of sensors::axes().
pub const CODES: [u16; 9] = [0, 1, 2, 3, 4, 5, 0x10, 0x11, 0x12];
/// A frame is 10 events (9 axes, SYN_REPORT): more than this many waiting for the guest's buffers and the new frame is
/// dropped (counted on the hub's line), so the guest never gets a backlog of stale motion. 6 frames: 120 ms at 50 Hz.
pub const MAX_WAITING: u32 = 60;
/// Minimum interval between motion frames sent to the guest (20 ms = 50 Hz). On S24 Ultra (Batch 12), Samsung's SSC
/// sensor hub delivered 236 Hz (14,172 frames/min, 141,000 virtio-input events/min) onto the same shared virtio-input
/// IRQ & worker as the touchscreen, causing ~7,000 trapped ArmCpu interrupts per 30 s while iOS only emitted ~60 Hz
/// reports; capping at 50 Hz matches the guest's consumer rate and cuts ~80% of wasted motion IRQs.
pub const MIN_INTERVAL_NS: u64 = 20_000_000;

/// Monotonic rate limiter for host sensor-hub motion callbacks (`MIN_INTERVAL_NS` = 50 Hz).
pub struct RateLimiter {
    min_interval_ns: u64,
    last_ns: AtomicU64,
}

impl RateLimiter {
    pub const fn new(min_interval_ns: u64) -> Self {
        Self { min_interval_ns, last_ns: AtomicU64::new(0) }
    }

    /// True if a frame at `now_ns` (monotonic ns, > 0) should be delivered; updates `last_ns` when allowed.
    pub fn allow(&self, now_ns: u64) -> bool {
        if self.min_interval_ns == 0 {
            return true;
        }
        let now = now_ns.max(1);
        let prev = self.last_ns.load(Ordering::Relaxed);
        if prev != 0 && now.saturating_sub(prev) < self.min_interval_ns {
            return false;
        }
        self.last_ns.store(now, Ordering::Relaxed);
        true
    }

    /// Sends `m` at explicit monotonic timestamp `now_ns` when allowed by the rate limit and backlog bound.
    pub fn send_at(&self, dev: &Virtio<Input>, m: &Motion, now_ns: u64) -> bool {
        if !self.allow(now_ns) {
            return false;
        }
        send(dev, m)
    }

    /// Sends `m` using the host monotonic clock when allowed by the rate limit and backlog bound.
    pub fn send(&self, dev: &Virtio<Input>, m: &Motion) -> bool {
        self.send_at(dev, m, xh_core::time::monotonic_ns())
    }
}

/// Names the device and states its axes (before the guest reads its configuration).
pub fn guest_device(dev: &InputDev, mag: bool) {
    virtio_input::set_identity(dev, "OneiOS motion sensors", "xnuhost-motion", &[]);
    virtio_input::set_props(dev, INPUT_PROP_ACCELEROMETER);
    let (a, g, m) = (sensors::ACCEL_MAX, sensors::GYRO_MAX, sensors::MAG_MAX);
    // the resolutions as the kernel states them: units per g (none for g), per degree per second, per microtesla
    for (i, &code) in CODES.iter().enumerate() {
        let (max, res) = match i {
            0..=2 => (a, sensors::PER_G as i32),
            3..=5 => (g, sensors::PER_DEG_S as i32),
            _ if mag => (m, sensors::PER_UT as i32),
            _ => continue,
        };
        virtio_input::set_abs(dev, u32::from(code), -max, max, res);
    }
}

/// One frame to the guest; false (nothing sent) when the guest is behind.
pub fn send(dev: &Virtio<Input>, m: &Motion) -> bool {
    if virtio_input::backlog(dev) > MAX_WAITING {
        return false;
    }
    let v = sensors::axes(m);
    let n = if m.have_mag { 9 } else { 6 };
    for (&code, &value) in CODES.iter().zip(v.iter()).take(n) {
        virtio_input::event(dev, EV_ABS, code, value);
    }
    virtio_input::event(dev, EV_SYN, SYN_REPORT, 0);
    true
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_device_is_a_motion_device_and_frames_carry_the_axes() {
        let dev = virtio_input::create(0, 0).unwrap();
        guest_device(&dev, true);
        // its frames reach the backlog whole (no guest buffers here): 10 events each, until the guest is too far behind
        let m = Motion {
            accel: [0.0, 0.0, 9.80665],
            gyro: [0.0, 0.0, 0.0],
            mag: [1.0, 2.0, 3.0],
            have_gyro: true,
            have_mag: true,
        };
        let mut sent = 0;
        while send(&dev, &m) {
            sent += 1;
            assert!(sent < 100);
        }
        assert_eq!(sent, 7); // 0, 10, .., 60 waiting: the eighth is dropped
        assert_eq!(virtio_input::backlog(&dev), 70);
        // without a magnetometer a frame is 7 events
        let dev = virtio_input::create(0, 0).unwrap();
        guest_device(&dev, false);
        assert!(send(&dev, &Motion { have_mag: false, ..m }));
        assert_eq!(virtio_input::backlog(&dev), 7);
    }

    #[test]
    fn rate_limiter_caps_high_rate_hub_to_50hz() {
        let dev = virtio_input::create(0, 0).unwrap();
        guest_device(&dev, true);
        let m = Motion {
            accel: [0.0, 0.0, 9.80665],
            gyro: [0.0, 0.0, 0.0],
            mag: [1.0, 2.0, 3.0],
            have_gyro: true,
            have_mag: true,
        };
        let limiter = RateLimiter::new(MIN_INTERVAL_NS); // 20 ms = 50 Hz
                                                         // Feed 236 Hz samples (~4.237 ms apart) for 100 ms (24 samples): only 5 fit in 100 ms (0, 21.2, 42.4, 63.6, 84.7 ms).
        let mut accepted = 0u32;
        let step_ns = 4_237_288u64;
        for i in 0..24u64 {
            if limiter.send_at(&dev, &m, 1_000_000_000 + i * step_ns) {
                accepted += 1;
            }
        }
        assert_eq!(accepted, 5, "236 Hz sensor stream over 100 ms must throttle to 5 frames (~50 Hz)");
        assert_eq!(virtio_input::backlog(&dev), 50);
    }
}
