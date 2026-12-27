// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The hosted kernel's speaker and microphone: oneios_audio_start, called once by oneios_drivers_start
// (drivers/bridge/OneiOSBridge.c; a weak default there for a kernel without this archive). It starts
// UniXNU-droidvm's virtio-snd transport (DroidVMVirtioSnd.c: xnuhost's /arm-io/virtio-snd, runtime/bridges/devices/
// virtio_snd.c), which publishes the two IOAudio2Devices of DroidVMAudio.cpp, says what attached, and starts a
// report thread: every 30 s while the counters move, one line of each side's counters (what an underrun, a late
// engine period or a refused selector looks like from inside the guest). oneios-audio-report=0 leaves it out.
//
// oneios-audio-selftest=SECONDS (1..10): 3 s after the start, a 1 kHz sine at -30 dBFS (quiet at any media volume)
// straight into the transport, before iOS's audio server runs: the guest kernel -> virtio-snd -> oneios-audio ->
// the phone's speaker path without iOS's audio stack. UniXNU-droidvm's droidvm-snd-selftest plays a full-scale
// sawtooth: not to be used with a speaker.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern void IOSleep(unsigned milliseconds);
extern int printf(const char *, ...);
extern int snprintf(char *, size_t, const char *, ...);
extern void droidvm_snd_start(void);
extern uint32_t droidvm_snd_play(const int16_t *frames, uint32_t count);
extern void droidvm_snd_running(bool output, bool input);
extern uint64_t mach_absolute_time(void);
extern void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
extern void clock_delay_until(uint64_t deadline);
extern char droidvm_snd_status[64];
extern volatile uint32_t droidvm_snd_found, droidvm_snd_stage, droidvm_snd_streams;
extern volatile uint64_t droidvm_snd_tx_periods, droidvm_snd_tx_drops, droidvm_snd_rx_periods, droidvm_snd_rx_empty, droidvm_snd_errors;
extern volatile uint32_t droidvm_audio_stage, droidvm_audio_out_running, droidvm_audio_in_running, droidvm_audio_clients;
extern volatile uint64_t droidvm_audio_periods, droidvm_audio_late, droidvm_audio_played, droidvm_audio_captured;
extern volatile uint64_t droidvm_audio_last_selector, droidvm_audio_selectors, droidvm_audio_bad_selectors, droidvm_audio_maps;
extern volatile int droidvm_audio_family_status, droidvm_audio_hog_owner;
// The staged DroidVMAudio.cpp's (staged/audio.rs): the Speaker's volume control (steps 0: none), the periods that look like a late HAL
// (short runs of silent periods between sound) and the HAL's write end as the engine last saw it.
extern volatile uint64_t oneios_audio_volume_raw, oneios_audio_volume_steps, oneios_audio_volume_sets, oneios_audio_volume_refused;
extern volatile uint64_t oneios_audio_volume_host;      // 1: the host carries the volume (xnuhost's back end), 0: a gain on the samples
extern volatile uint64_t oneios_audio_gaps, oneios_audio_gap_periods, oneios_audio_write_end;
// The Mic's data-source control (staged/audio.rs): how many sources it publishes (0: no control), the selection (4 bits each, the
// source's index + 1 in the order 'imic', 'smic', 'fmic', 0 ends it), and the sets: done, refused, IDs it does not publish.
extern volatile uint64_t oneios_audio_sources, oneios_audio_source_selected, oneios_audio_source_sets, oneios_audio_source_refused;
extern volatile uint64_t oneios_audio_source_unknown, oneios_audio_source_last_unknown;
// The Speaker's engine timing (staged/audio.rs): periods taken more than 5 ms after their deadline (stalls; how many above 20, 50 and
// 100 ms; the longest), and how many frames the HAL had written beyond a period's start when the engine took it (the extremes since
// the last line; "short": below one period, so the period went out unfinished).
extern volatile uint64_t oneios_audio_stalls, oneios_audio_stalls_20, oneios_audio_stalls_50, oneios_audio_stalls_100, oneios_audio_stall_max_us;
extern volatile uint64_t oneios_audio_ahead_short;
extern volatile uint64_t oneios_audio_stamps;
extern volatile int64_t oneios_audio_ahead_min, oneios_audio_ahead_max;

static void oneios_audio_report(void *arg, wait_result_t result) {
    (void)arg; (void)result;
    uint64_t last = 0;
    uint32_t last_clients = 0;
    for (;;) {
        IOSleep(30000);
        const uint64_t moved = droidvm_audio_periods + droidvm_audio_selectors + droidvm_snd_errors + oneios_audio_volume_sets +
                               oneios_audio_volume_refused + oneios_audio_gaps + oneios_audio_source_sets + oneios_audio_source_refused +
                               oneios_audio_stalls;
        if (moved == last && droidvm_audio_clients == last_clients) continue;
        last = moved;
        last_clients = droidvm_audio_clients;
        char volume[128];
        if (oneios_audio_volume_steps) {
            snprintf(volume, sizeof volume, "volume %llu of %llu %s (set %llu times, %llu refused)", oneios_audio_volume_raw,
                     oneios_audio_volume_steps, oneios_audio_volume_host ? "carried by the host" : "as a gain on the samples",
                     oneios_audio_volume_sets, oneios_audio_volume_refused);
        } else {
            snprintf(volume, sizeof volume, "no volume control");
        }
        char sources[128];
        if (oneios_audio_sources) {
            static const char *const names[3] = {"imic", "smic", "fmic"};
            char selected[24] = "";
            size_t at = 0;
            for (uint64_t packed = oneios_audio_source_selected; (packed & 15) && (packed & 15) <= 3 && at + 6 < sizeof selected; packed >>= 4)
                at += (size_t)snprintf(selected + at, sizeof selected - at, "%s%s", at ? "+" : "", names[(packed & 15) - 1]);
            snprintf(sources, sizeof sources, "mic sources %s (set %llu times, %llu refused, %llu unknown IDs, last %#llx)",
                     at ? selected : "none", oneios_audio_source_sets, oneios_audio_source_refused, oneios_audio_source_unknown,
                     oneios_audio_source_last_unknown);
        } else {
            snprintf(sources, sizeof sources, "no mic source control");
        }
        char timing[224];
        const int64_t ahead_min = oneios_audio_ahead_min, ahead_max = oneios_audio_ahead_max;
        oneios_audio_ahead_min = 0x7fffffffffffffffLL;
        oneios_audio_ahead_max = -0x7fffffffffffffffLL;
        size_t used = (size_t)snprintf(timing, sizeof timing, "%llu stalls (%llu above 20 ms, %llu above 50, %llu above 100, longest %llu ms), ",
                                       oneios_audio_stalls, oneios_audio_stalls_20, oneios_audio_stalls_50, oneios_audio_stalls_100,
                                       oneios_audio_stall_max_us / 1000);
        if (used >= sizeof timing) used = sizeof timing - 1;
        if (ahead_min <= ahead_max) {
            snprintf(timing + used, sizeof timing - used, "HAL ahead %lld..%lld frames (%llu short)", ahead_min, ahead_max,
                     oneios_audio_ahead_short);
        } else {
            snprintf(timing + used, sizeof timing - used, "no speaker period since the last line");
        }
        printf("ONEIOS AUDIO: speaker %s, mic %s, %u clients (hog %d), %llu selectors (%llu refused, last %llu), %llu maps; "
               "engine %llu periods, %llu zero stamps, %llu late, %llu frames played, %llu captured, %llu short gaps (%llu periods), HAL write end %llu; "
               "%s; %s; %s; virtio-snd %llu tx periods, %llu dropped "
               "(host behind), %llu rx periods, %llu rx empty, %llu errors\n",
               droidvm_audio_out_running ? "running" : "idle", droidvm_audio_in_running ? "running" : "idle", droidvm_audio_clients,
               droidvm_audio_hog_owner, droidvm_audio_selectors, droidvm_audio_bad_selectors, droidvm_audio_last_selector,
               droidvm_audio_maps, droidvm_audio_periods, oneios_audio_stamps, droidvm_audio_late, droidvm_audio_played, droidvm_audio_captured,
               oneios_audio_gaps, oneios_audio_gap_periods, oneios_audio_write_end, timing, volume, sources,
               droidvm_snd_tx_periods, droidvm_snd_tx_drops, droidvm_snd_rx_periods, droidvm_snd_rx_empty, droidvm_snd_errors);
    }
}

// One period of 1 kHz at 48 kHz, amplitude 1000 (-30 dBFS).
static const int16_t oneios_sine[48] = {
    0, 131, 259, 383, 500, 609, 707, 793, 866, 924, 966, 991, 1000, 991, 966, 924, 866, 793, 707, 609, 500, 383, 259, 131,
    0, -131, -259, -383, -500, -609, -707, -793, -866, -924, -966, -991, -1000, -991, -966, -924, -866, -793, -707, -609,
    -500, -383, -259, -131};

static void oneios_audio_selftest(void *arg, wait_result_t result) {
    (void)result;
    const uint32_t seconds = (uint32_t)(uintptr_t)arg, periods = seconds * 200;
    static int16_t period[240 * 2];
    IOSleep(3000);
    droidvm_snd_running(true, false);
    uint32_t frame = 0, sent = 0, refused = 0;
    uint64_t step, deadline = mach_absolute_time();
    nanoseconds_to_absolutetime(5000000, &step);            // 240 frames at 48 kHz
    for (uint32_t p = 0; p < periods; ++p) {
        for (uint32_t i = 0; i < 240; ++i, ++frame) period[2 * i] = period[2 * i + 1] = oneios_sine[frame % 48];
        if (droidvm_snd_play(period, 240) == 240) sent++;
        else refused++;
        deadline += step;           // on the guest's clock, as DroidVMAudio's engine paces its periods
        clock_delay_until(deadline);
    }
    IOSleep(100);
    droidvm_snd_running(false, false);
    printf("ONEIOS AUDIO: self-test: %u of %u periods of 1 kHz at -30 dBFS sent (%u refused: no free slot)\n", sent, periods, refused);
}

// asoft-timer-test=SECONDS: the Speaker engine's wait without a sound device. asoft-timer-test-after seconds after the start
// (default 240: the boot's own load is over), a thread waits for one 5 ms deadline after another on the guest's clock with
// clock_delay_until, as DroidVMAudio's engine does, and counts the deadlines it came back from more than 5 ms late (a lateness
// that grew: the ones after a stall are each 5 ms less late). Each one above 20 ms gets a line of its own at once (the host
// stamps it), and every 30 s the counts.
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
static void oneios_timer_test(void *arg, wait_result_t result) {
    (void)result;
    const uint32_t seconds = (uint32_t)(uintptr_t)arg;
    uint32_t after = 240;
    PE_parse_boot_argn("asoft-timer-test-after", &after, sizeof(after));
    IOSleep(after * 1000);
    uint64_t step, deadline = mach_absolute_time(), stalls = 0, over20 = 0, over50 = 0, over100 = 0, longest = 0, last = 0, behind = 0;
    nanoseconds_to_absolutetime(5000000, &step);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
    printf("ASOFT TIMER: test: %u s of 5 ms waits\n", seconds);
#else /* united: iOS */
    printf("ONEIOS TIMER: test: %u s of 5 ms waits\n", seconds);
#endif /* united */
    for (uint32_t p = 0; p < seconds * 200; ++p) {
        deadline += step;
        if (mach_absolute_time() > deadline + step) behind++;
        else clock_delay_until(deadline);
        const uint64_t now = mach_absolute_time();
        uint64_t late = 0;
        if (now > deadline) absolutetime_to_nanoseconds(now - deadline, &late);
        late /= 1000;
        if (late > 5000 && late > last + 2500) {
            stalls++;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
            if (late > 20000) { over20++; printf("ASOFT TIMER: wait %u came back %llu ms late\n", p, late / 1000); }
#else /* united: iOS */
            if (late > 20000) { over20++; printf("ONEIOS TIMER: wait %u came back %llu ms late\n", p, late / 1000); }
#endif /* united */
            if (late > 50000) over50++;
            if (late > 100000) over100++;
            if (late > longest) longest = late;
        }
        last = late;
        if ((p + 1) % 6000 == 0 || p + 1 == seconds * 200)
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
            printf("ASOFT TIMER: %u waits: %llu stalls (%llu above 20 ms, %llu above 50, %llu above 100, longest %llu ms), %llu not waited (behind)\n",
#else /* united: iOS */
            printf("ONEIOS TIMER: %u waits: %llu stalls (%llu above 20 ms, %llu above 50, %llu above 100, longest %llu ms), %llu not waited (behind)\n",
#endif /* united */
                   p + 1, stalls, over20, over50, over100, longest / 1000, behind);
    }
}

void oneios_audio_start(void) {
    droidvm_snd_start();
    const bool up = droidvm_snd_stage == 3;
    printf("ONEIOS AUDIO: %s: virtio-snd %s (found %u, stage %u, %u streams); IOAudio2 devices: %s (stage %u, family %d)\n",
           up && droidvm_audio_stage == 4 ? "on" : "off", droidvm_snd_status[0] ? droidvm_snd_status : "not found",
           droidvm_snd_found, droidvm_snd_stage, droidvm_snd_streams,
           droidvm_audio_stage == 4 ? "Speaker and Mic published" : droidvm_audio_stage == 3 ? "none published" :
           droidvm_audio_stage ? "IOAudio2Family's classes not linked" : "not attached (droidvm-audio=0?)",
           droidvm_audio_stage, droidvm_audio_family_status);
    uint32_t report = 1;
    PE_parse_boot_argn("oneios-audio-report", &report, sizeof(report));
    thread_t thread;
    if (report && kernel_thread_start(oneios_audio_report, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    uint32_t timer_test = 0;
    if (PE_parse_boot_argn("asoft-timer-test", &timer_test, sizeof(timer_test)) && timer_test) {
        if (timer_test > 3600) timer_test = 3600;
        if (kernel_thread_start(oneios_timer_test, (void *)(uintptr_t)timer_test, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
    uint32_t selftest = 0;
    if (up && PE_parse_boot_argn("oneios-audio-selftest", &selftest, sizeof(selftest)) && selftest) {
        if (selftest > 10) selftest = 10;
        if (kernel_thread_start(oneios_audio_selftest, (void *)(uintptr_t)selftest, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
}
