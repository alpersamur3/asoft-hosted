// SPDX-License-Identifier: MIT
// OneiOS: the scan time of each touch frame, appended to the staged DroidVMVirtioInput.c by build-oneios-hid.py.
//
// xnuhost (runtime/xnuhost/src/input.c) puts EV_MSC / MSC_TIMESTAMP before each touch frame's SYN_REPORT: the low 32
// bits of the time the host's kernel stamped the frame with, in ticks of the counter mach_absolute_time reads (the
// guest reads the host's CNTVCT_EL0 itself, so the two clocks are one). Here that time is rebuilt to 64 bits, against
// the counter now, and:
//   - oneios_touch_frame_time holds it while the frame is reported: NativeHidInput's touch report goes to the family
//     with handleReportWithTime(that time) instead of handleReport's "now", so every HID event backboardd gets carries
//     the time the finger was where the event says (what a digitizer's own timestamps give an iPhone). 0 between
//     frames, but for the held-finger reports below, which carry the time they stand for.
//   - oneios_touch_latency counts, for the log line (OneiOSHidInput.cpp), how long after the scan the worker had the
//     frame and how long after the scan its HID report had been handed to the event driver (which queues the events
//     for backboardd inside that call).
// A scan time more than ONEIOS_TOUCH_SCAN_MAX_MS old, or in the future, is not used (a host without this code sends
// none; a guest clock with an offset would give one): the frame is stamped "now" and counted in [1].
//
// A held finger (oneios_touch_still, called by the worker instead of the source's touch_still). Linux sends no frame for
// a finger that does not move, and iOS reads a held finger from a digitizer that reports every contact on every scan;
// the source therefore publishes the set again, one axis unit off, when no frame has been handled for 8 ms, stamped
// "now". The S25's panel scans at 120 Hz: 8.3 ms between frames, 5..11.7 ms between the frames of a real swipe as the
// kernel stamps them. So that resend fell between the frames of a moving finger: in the phone's sessions of 2026-11-16
// 14:28 and 2026-11-17 10:09 (real fingers) 23-24 % of the quick swipes (3..48 frames, at most 400 ms, no gap of 20 ms)
// had at least one. Each told iOS that the finger had stopped for 8 ms in the middle of a swipe, or just before its lift, and
// as it was stamped "now" while the frames carry their scan time, the next frame, scanned before that "now", was
// moved to 1 tick after it (NativeHidInput keeps report times increasing): a whole frame's travel in 1 tick. UIKit's
// velocity at the lift, which decides a page swipe or a fling, read either near zero or absurd.
// Here the panel's frame period P is measured from the scan times of consecutive frames while a finger is down (120 Hz
// until measured), a set is reported again only when no frame has been scanned for 2.5 P (in 612 real gestures of those
// sessions the longest gap was 15.8 ms, 1.9 P, and 12.3 ms in all others), and each such report is stamped where the
// panel's next scan would have been: the last report's time + P. A held finger is thus reported at the panel's own rate
// on the scan clock (from 2.5 P after it stopped, each report 1.5 P after the time it stands for), and a moving finger
// never. A frame without a scan time leaves it to the source's touch_still.

#define ONEIOS_TOUCH_SCAN_MAX_MS 1000
#define ONEIOS_TOUCH_PERIOD_DEFAULT_NS 8333333ull    // 120 Hz until measured
#define ONEIOS_TOUCH_PERIOD_MIN_NS 2000000ull
#define ONEIOS_TOUCH_PERIOD_MAX_NS 20000000ull

// The scan time of the frame being reported (mach_absolute_time), 0 = none.
volatile uint64_t oneios_touch_frame_time;
// [0] frames with a usable scan time, [1] frames without one, then in microseconds: [2] the sum, [3] the least and
// [4] the most of the worker's delay (the frame's SYN_REPORT taken from the queue, after the scan), [5] [6] [7] the
// same of the report's (the frame's last HID report handed to the event driver). The logger reads and clears them.
volatile uint64_t oneios_touch_latency[8];

// The panel's frame period as measured (mach_absolute_time ticks; 0 until the first frame), and in microseconds for the
// log line (OneiOSHidInput.cpp).
volatile uint64_t oneios_touch_period;
volatile uint32_t oneios_touch_period_us;

static uint32_t oneios_touch_scan_low;
static bool oneios_touch_scan_set;
static uint64_t oneios_touch_scan_full;
// The last frame's scan time (0: none yet), the time of the last report of the fingers down (a frame's scan time, or a
// held-finger report's time; 0: the last frame had no scan time), and whether that report was the one-unit-off one.
static uint64_t oneios_touch_last_scan, oneios_touch_held_at;
static bool oneios_touch_held_off;

static void oneios_touch_scan(int32_t value) {
    oneios_touch_scan_low = (uint32_t)value;
    oneios_touch_scan_set = true;
}

static uint64_t oneios_touch_us(uint64_t ticks) {
    uint64_t ns;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000;
}

// The panel's frame period: from the gap between two frames in a row while a finger was down, when it lies within half a
// period of the estimate (a longer one is a scan the panel did not report, not its period); 1/16 of the difference.
static void oneios_touch_period_sample(uint64_t gap) {
    static uint64_t least, most;
    if (!least) {
        nanoseconds_to_absolutetime(ONEIOS_TOUCH_PERIOD_MIN_NS, &least);
        nanoseconds_to_absolutetime(ONEIOS_TOUCH_PERIOD_MAX_NS, &most);
    }
    uint64_t period = oneios_touch_period;
    if (2 * gap < period || 2 * gap > 3 * period) return;
    period = gap > period ? period + (gap - period) / 16 : period - (period - gap) / 16;
    oneios_touch_period = period < least ? least : period > most ? most : period;
    oneios_touch_period_us = (uint32_t)oneios_touch_us(oneios_touch_period);
}

// A least of 0 is "none yet" (the logger clears it): a delay under 1 us counts as 1.
static void oneios_touch_count(unsigned at, uint64_t us) {
    if (!us) us = 1;
    oneios_touch_latency[at] = oneios_touch_latency[at] + us;
    if (!oneios_touch_latency[at + 1] || us < oneios_touch_latency[at + 1]) oneios_touch_latency[at + 1] = us;
    if (us > oneios_touch_latency[at + 2]) oneios_touch_latency[at + 2] = us;
}

// Before touch_frame(): the frame's scan time, if xnuhost sent one and it is plausible. droidvm_order_count is still
// the number of fingers down before this frame.
static void oneios_touch_frame_begin(void) {
    static uint64_t limit;
    if (!limit) nanoseconds_to_absolutetime((uint64_t)ONEIOS_TOUCH_SCAN_MAX_MS * NSEC_PER_MSEC, &limit);
    if (!oneios_touch_period) {
        uint64_t period;
        nanoseconds_to_absolutetime(ONEIOS_TOUCH_PERIOD_DEFAULT_NS, &period);
        oneios_touch_period = period;
        oneios_touch_period_us = (uint32_t)oneios_touch_us(period);
    }
    const uint64_t now = mach_absolute_time();
    oneios_touch_frame_time = 0;
    oneios_touch_scan_full = 0;
    if (oneios_touch_scan_set) {
        const uint64_t ago = (uint32_t)((uint32_t)now - oneios_touch_scan_low);   // modulo 2^32: the low bits' distance
        if (ago < limit && ago <= now) oneios_touch_scan_full = now - ago;
    }
    oneios_touch_scan_set = false;
    oneios_touch_held_at = oneios_touch_scan_full;
    oneios_touch_held_off = false;
    if (!oneios_touch_scan_full) {
        oneios_touch_latency[1] = oneios_touch_latency[1] + 1;
        return;
    }
    if (droidvm_order_count && oneios_touch_last_scan && oneios_touch_scan_full > oneios_touch_last_scan)
        oneios_touch_period_sample(oneios_touch_scan_full - oneios_touch_last_scan);
    oneios_touch_last_scan = oneios_touch_scan_full;
    oneios_touch_latency[0] = oneios_touch_latency[0] + 1;
    oneios_touch_count(2, oneios_touch_us(now - oneios_touch_scan_full));
    oneios_touch_frame_time = oneios_touch_scan_full;
}

// After touch_frame(): its reports are with the event driver.
static void oneios_touch_frame_end(void) {
    oneios_touch_frame_time = 0;
    if (oneios_touch_scan_full) oneios_touch_count(5, oneios_touch_us(mach_absolute_time() - oneios_touch_scan_full));
}

// The worker's look while fingers are down (every DROIDVM_INPUT_POLL_MS, and after each frame): the set again when the
// panel has scanned nothing for 2.5 periods, stamped one period after the last report, one axis unit off every other
// time (an unchanged report is no event for iOS). At most one report a look; a worker that did not run for longer than
// four periods starts again 1.5 periods back from now instead of filling the gap.
static void oneios_touch_still(void) {
    if (!droidvm_order_count) return;
    if (!oneios_touch_held_at) {
        touch_still();
        return;
    }
    const uint64_t period = oneios_touch_period, wait = period + period / 2;
    if (mach_absolute_time() < oneios_touch_held_at + period + wait) return;
    // A frame the host handed over since the worker's look goes first (the device's queue, once more).
    for (unsigned k = 0; k < droidvm_input_count; ++k) input_poll(&droidvm_inputs[k]);
    const uint64_t now = mach_absolute_time();
    if (!droidvm_order_count || !oneios_touch_held_at || now < oneios_touch_held_at + period + wait) return;
    uint64_t at = oneios_touch_held_at + period;
    if (now - at > 4 * period) at = now - wait;
    struct droidvm_finger set[DROIDVM_TOUCH_FINGERS];
    oneios_touch_held_off = !oneios_touch_held_off;
    for (unsigned i = 0; i < droidvm_order_count; ++i) {
        set[i] = droidvm_order[i];
        if (oneios_touch_held_off) set[i].x += set[i].x < DROIDVM_TOUCH_AXIS_X - 1 ? 1 : -1;
    }
    oneios_touch_frame_time = at;
    touch_publish(set, droidvm_order_count);
    oneios_touch_frame_time = 0;
    oneios_touch_held_at = at;
    droidvm_input_still = droidvm_input_still + 1;
}
