// SPDX-License-Identifier: MIT
// Host test of OneiOSTouchTime.inc: the held-finger reports and the panel's frame period, with the transport's parts the
// file uses stubbed (DroidVMVirtioInput.c: the finger order, touch_publish, input_poll, and its own touch_still as the
// source has it), on a 24 MHz counter. The transport's worker is simulated: it wakes at each frame's arrival (the
// interrupt) and 4 ms after its last look while a finger is down (DROIDVM_INPUT_POLL_MS), looks at the queue, then
// calls the held-finger function. Each report gets the time NativeHidInput's submitTouchReport gives it (the frame time,
// "now" without one, always later than the last report's).
//
// The same 120 Hz swipes (gaps of 5..11.7 ms as the S25's kernel stamps them) run once through the source's
// touch_still and once through oneios_touch_still; a report of the finger that did not move it while the finger was
// moving (a stop), or one less than 1 ms after the last (a jump), is counted.
//   cc -std=c11 -Wall -Wextra -Werror test_touch_time.c -o /tmp/t && /tmp/t
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NSEC_PER_MSEC 1000000ull
#define DROIDVM_TOUCH_FINGERS 10
#define DROIDVM_TOUCH_AXIS_X 30480
#define DROIDVM_TOUCH_STILL_MS 8
#define DROIDVM_INPUT_POLL_MS 4
#define TICKS(ns) ((uint64_t)(ns) * 24 / 1000)   // 24 MHz, the guest's timebase on the S25

static uint64_t now_ticks;
static uint64_t mach_absolute_time(void) { return now_ticks; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) { *ticks = TICKS(ns); }
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks * 1000 / 24; }

struct droidvm_finger { uint8_t device, slot, id; bool fresh; int32_t x, y; };
struct droidvm_input { int unused; };
static struct droidvm_finger droidvm_order[DROIDVM_TOUCH_FINGERS];
static unsigned droidvm_order_count, droidvm_input_count = 1;
static struct droidvm_input droidvm_inputs[1];
static volatile uint64_t droidvm_input_still;
static uint64_t droidvm_published_time;

static void touch_publish(const struct droidvm_finger *fingers, unsigned count);
static void input_poll(struct droidvm_input *d);
static void touch_still(void);

#include "OneiOSTouchTime.inc"

// ---- the reports ------------------------------------------------------------------------------------------------
#define MAX_REPORTS 4096
struct report { uint64_t time; int32_t x; unsigned count; bool resend; };
static struct report reports[MAX_REPORTS];
static unsigned nreports;
static bool publishing_resend;

static void touch_publish(const struct droidvm_finger *fingers, unsigned count) {
    droidvm_published_time = mach_absolute_time();
    uint64_t time = oneios_touch_frame_time, now = mach_absolute_time();
    if (!time || time > now) time = now;                                     // NativeHidInput's submitTouchReport
    if (nreports && time <= reports[nreports - 1].time) time = reports[nreports - 1].time + 1;
    if (nreports < MAX_REPORTS) reports[nreports++] = (struct report){ time, count ? fingers[0].x : -1, count, publishing_resend };
}

// The source's touch_still (DroidVMVirtioInput.c at f9121cd), unchanged but for the flag the test reads.
static void touch_still(void) {
    static uint64_t interval;
    static bool off;
    if (!interval) nanoseconds_to_absolutetime((uint64_t)DROIDVM_TOUCH_STILL_MS * NSEC_PER_MSEC, &interval);
    if (!droidvm_order_count || mach_absolute_time() - droidvm_published_time < interval) return;
    struct droidvm_finger noisy[DROIDVM_TOUCH_FINGERS];
    off = !off;
    for (unsigned i = 0; i < droidvm_order_count; ++i) {
        noisy[i] = droidvm_order[i];
        if (off) noisy[i].x += noisy[i].x < DROIDVM_TOUCH_AXIS_X - 1 ? 1 : -1;
    }
    publishing_resend = true;
    touch_publish(noisy, droidvm_order_count);
    publishing_resend = false;
    droidvm_input_still = droidvm_input_still + 1;
}

// ---- the frames and the worker ------------------------------------------------------------------------------------
#define MAX_FRAMES 4096
struct frame { uint64_t scan, arrive; int32_t x; bool down, timed; };
static struct frame frames[MAX_FRAMES];
static unsigned nframes, next_frame;

static void add_frame(uint64_t scan_ns, uint64_t latency_ns, int32_t x, bool down, bool timed) {
    frames[nframes++] = (struct frame){ TICKS(scan_ns), TICKS(scan_ns + latency_ns), x, down, timed };
}

// One frame of one finger: its scan time (EV_MSC), then the SYN_REPORT as the transport handles it.
static void input_poll(struct droidvm_input *d) {
    (void)d;
    while (next_frame < nframes && frames[next_frame].arrive <= now_ticks) {
        if (frames[next_frame].timed) oneios_touch_scan((int32_t)(uint32_t)frames[next_frame].scan);
        oneios_touch_frame_begin();
        droidvm_order_count = frames[next_frame].down;
        droidvm_order[0].x = frames[next_frame].x;
        touch_publish(droidvm_order, droidvm_order_count);
        oneios_touch_frame_end();
        next_frame++;
    }
}

static uint32_t rng = 2463534242u;
static unsigned rnd(unsigned n) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng % n; }   // xorshift32
#ifndef WAKE_NS
#define WAKE_NS 1500000     // the worker's 4 ms sleep ends 0.1..1.6 ms late (timer coalescing, the host's wake-up)
#endif
#ifndef JITTER_NS
#define JITTER_NS 800000    // the kernel's stamp 0..0.8 ms after the scan
#endif

// The worker until the last frame is handled and no finger is down: a wake at each arrival, else 4 ms after the last
// look (plus 50..250 us of wake-up) while a finger is down.
static void run_worker(bool ours) {
    uint64_t deadline = 0;
    while (next_frame < nframes || droidvm_order_count) {
        uint64_t wake = next_frame < nframes ? frames[next_frame].arrive : UINT64_MAX;
        if (droidvm_order_count && deadline < wake) wake = deadline;
        if (wake == UINT64_MAX) break;
        now_ticks = wake;
        input_poll(&droidvm_inputs[0]);
        now_ticks += TICKS(20000);                       // the look itself
        if (ours) oneios_touch_still(); else touch_still();
        deadline = now_ticks + TICKS(DROIDVM_INPUT_POLL_MS * NSEC_PER_MSEC + 100000 + rnd(WAKE_NS));
    }
}

static void reset(void) {
    nreports = nframes = next_frame = 0;
    droidvm_order_count = 0;
    droidvm_published_time = 0;
    droidvm_input_still = 0;
    oneios_touch_last_scan = oneios_touch_held_at = 0;
    oneios_touch_held_off = false;
}

// Swipes like a real finger's at 120 Hz: n frames 8.33 ms apart as scanned, the kernel's stamps 0..1.3 ms late (now and
// then 3.3 ms), the guest's worker 0.1..0.7 ms after that (now and then 2.5 ms); x moves 300 units a frame; the lift one
// period after the last move. Returns the number of swipes that got a stop or a jump.
static unsigned swipes(bool ours, unsigned count, unsigned *stops, unsigned *jumps, uint64_t *t0) {
    unsigned bad_swipes = 0;
    *stops = *jumps = 0;
    for (unsigned s = 0; s < count; s++) {
        reset();
        unsigned n = 6 + rnd(12);
        uint64_t base = *t0;
        for (unsigned f = 0; f <= n; f++) {
            uint64_t scan = base + f * 8333333ull + rnd(JITTER_NS) + (rnd(25) == 0 ? 2500000 : 0);
            uint64_t latency = 100000 + rnd(300000) + (rnd(25) == 0 ? 2000000 : 0);
            add_frame(scan, latency, 1000 + (int32_t)f * 300, f < n, true);
        }
        run_worker(ours);
        unsigned bad = 0;
        for (unsigned i = 1; i < nreports; i++) {
            bool moving = reports[i].count && reports[i - 1].count && i + 1 < nreports;   // not the down, not the lift
            int32_t dx = reports[i].x - reports[i - 1].x;
            if (moving && dx > -2 && dx < 2) { (*stops)++; bad++; }
            if (reports[i].time - reports[i - 1].time < TICKS(1000000)) { (*jumps)++; bad++; }
        }
        bad_swipes += bad != 0;
        *t0 += 2000000000ull;
    }
    return bad_swipes;
}

#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    int failures = 0;
    uint64_t t0 = 1000000000000ull;

    // 1. Quick swipes: the source's resend falls between the frames; ours never does.
    unsigned stops, jumps, bad = swipes(false, 400, &stops, &jumps, &t0);
    printf("touch_still (the source's): %u of 400 modelled swipes with a stop or a jump (%u stops, %u jumps)\n", bad, stops, jumps);
    CHECK(bad > 0);
    bad = swipes(true, 400, &stops, &jumps, &t0);
    printf("oneios_touch_still: %u of 400 modelled swipes with a stop or a jump (%u stops, %u jumps), %llu resends\n", bad, stops, jumps,
           (unsigned long long)droidvm_input_still);
    CHECK(bad == 0 && stops == 0 && jumps == 0);

    // 2. The period, measured from those swipes: 8.33 ms within 0.25 ms.
    uint64_t period_ns;
    absolutetime_to_nanoseconds(oneios_touch_period, &period_ns);
    printf("period after the swipes: %llu us\n", (unsigned long long)(period_ns / 1000));
    CHECK(period_ns > 8083333 && period_ns < 8583333);

    // 3. A finger that moves 10 frames, is held 300 ms, then lifts: resends from 2.5 periods after the last move, one
    //    period apart on the scan clock, every other one a unit off; the lift after them, later than the last.
    reset();
    for (unsigned f = 0; f < 10; f++) add_frame(t0 + f * 8333333ull, 300000, 5000 + (int32_t)f * 200, true, true);
    uint64_t last = t0 + 9 * 8333333ull;
    add_frame(last + 300000000ull, 300000, 6800, false, true);
    run_worker(true);
    unsigned resends = 0, first = 0;
    bool spaced = true, wobble = true, increasing = true;
    for (unsigned i = 1; i < nreports; i++) increasing = increasing && reports[i].time > reports[i - 1].time;
    for (unsigned i = 0; i < nreports; i++) {
        if (reports[i].time <= TICKS(last + 300000)) continue;           // the moves
        if (!reports[i].count) break;                                    // the lift
        if (!resends) first = i;
        resends++;
        if (resends > 1 && reports[i].time - reports[i - 1].time != oneios_touch_period) spaced = false;
        if (reports[i].x != (resends % 2 ? 6801 : 6800)) wobble = false;
    }
    printf("held 300 ms: %u resends, the first stands for %llu us after the last move\n", resends,
           (unsigned long long)((reports[first].time - TICKS(last)) * 1000 / 24 / 1000));
    CHECK(resends >= 30 && resends <= 35);
    CHECK(spaced && wobble && increasing);
    CHECK(reports[nreports - 1].count == 0 && reports[nreports - 1].time == TICKS(last + 300000000ull));   // the lift, at its scan time
    uint64_t first_at = reports[first].time - TICKS(last);
    CHECK(first_at + 2 >= oneios_touch_period && first_at <= oneios_touch_period + 2);   // the stamp: one period after the last move

    // 4. A frame the host handed over after the worker's look, found when a resend is due, goes first: it is reported at
    //    its scan time and no resend comes before it.
    reset();
    add_frame(t0 + 1000000000ull, 300000, 7000, true, true);
    now_ticks = TICKS(t0 + 1000000000ull + 300000);
    input_poll(&droidvm_inputs[0]);
    add_frame(t0 + 1000000000ull + 16666667ull, 4000000, 7300, true, true);    // scanned 2 periods on, 4 ms on its way
    now_ticks = TICKS(t0 + 1000000000ull + 21000000ull);                       // a look past 2.5 periods
    oneios_touch_still();
    CHECK(nreports == 2 && reports[1].x == 7300 && !reports[1].resend && droidvm_input_still == 0);
    CHECK(reports[1].time == TICKS(t0 + 1000000000ull + 16666667ull));

    // 5. Frames without a scan time (a host that sends none): the source's resend, 8 ms after the last one was handled.
    reset();
    add_frame(t0 + 2000000000ull, 300000, 9000, true, false);
    add_frame(t0 + 2000000000ull + 50000000ull, 300000, 9000, false, false);
    run_worker(true);
    CHECK(droidvm_input_still >= 4);

    // 6. A worker that did not run for a second: one resend 1.5 periods before now, not the second's worth.
    reset();
    add_frame(t0 + 3000000000ull, 300000, 9000, true, true);
    now_ticks = TICKS(t0 + 3000000000ull + 300000);
    input_poll(&droidvm_inputs[0]);
    now_ticks += TICKS(1000000000ull);
    oneios_touch_still();
    CHECK(nreports == 2 && droidvm_input_still == 1);
    CHECK(reports[1].time == now_ticks - oneios_touch_period - oneios_touch_period / 2);
    oneios_touch_still();
    CHECK(nreports == 2);   // the next one a period later

    // 7. A panel at 240 Hz (4.17 ms) moves the estimate there; scans it did not report (2 or 3 periods) do not count.
    reset();
    uint64_t t = t0 + 4000000000ull;
    for (unsigned f = 0; f < 600; f++) {
        t += (f % 9 == 8 ? 2 : 1) * 4166667ull + rnd(400000);
        add_frame(t, 200000, 100 + (int32_t)f, true, true);
    }
    add_frame(t + 4166667ull, 200000, 100, false, true);
    run_worker(true);
    absolutetime_to_nanoseconds(oneios_touch_period, &period_ns);
    printf("period at 240 Hz: %llu us\n", (unsigned long long)(period_ns / 1000));
    CHECK(period_ns > 4000000 && period_ns < 4600000);

    printf("hid: OneiOSTouchTime.inc %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
