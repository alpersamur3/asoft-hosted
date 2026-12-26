// SPDX-License-Identifier: MIT
// OneiOS: the phone's buttons, appended to the staged DroidVMVirtioInput.c by build-oneios-hid.py.
//
// xnuhost's virtio-input device carries the touch screen's events and the side keys' (runtime/xnuhost/src/input.c:
// evdev codes unchanged, read without a grab, so the switch's Volume Up + Volume Down watcher sees them too).
// input_event() hands every EV_KEY here first. The pressed set goes to NativeHidInput's button sink as the bits of
// its report 2:
//   bit 0  Consumer / Menu (Home)             KEY_HOMEPAGE (172)   no such key on the S24 Ultra: for a host that has one
//   bit 1  Consumer / Power                   KEY_POWER (116)
//   bit 2  Consumer / Volume Increment        KEY_VOLUMEUP (115)
//   bit 3  Consumer / Volume Decrement        KEY_VOLUMEDOWN (114)
//   bit 4  Telephony / Ring Enable            KEY_MUTE (113): each press flips the switch; oneios_hid_ringer_set()
//                                             sets it. The S24 Ultra has no ringer switch either.
// Whether iOS 27 reads Ring Enable = 1 as "ring" is not checked on this build (a guess from older releases).
enum { ONEIOS_KEY_MUTE = 113, ONEIOS_KEY_VOLUMEDOWN = 114, ONEIOS_KEY_VOLUMEUP = 115, ONEIOS_KEY_POWER = 116, ONEIOS_KEY_HOMEPAGE = 172 };
enum { ONEIOS_BUTTON_HOME = 1, ONEIOS_BUTTON_POWER = 2, ONEIOS_BUTTON_VOLUME_UP = 4, ONEIOS_BUTTON_VOLUME_DOWN = 8, ONEIOS_BUTTON_RINGER = 16 };

static void (*oneios_buttons_sink)(void *, uint32_t);
static void *oneios_buttons_sink_context;
static uint32_t oneios_buttons_mask;
// For the log (OneiOSHidInput.cpp): key events taken, and button states handed to the sink.
volatile uint64_t oneios_hid_key_events, oneios_hid_button_reports;

static void oneios_buttons_publish(void) {
    void (*sink)(void *, uint32_t) = __atomic_load_n(&oneios_buttons_sink, __ATOMIC_ACQUIRE);
    if (!sink) return;
    sink(oneios_buttons_sink_context, oneios_buttons_mask);
    oneios_hid_button_reports = oneios_hid_button_reports + 1;
}

// NativeHidInput's buttons device installs its sink here when it starts (and removes it when it stops).
void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    oneios_buttons_sink_context = context;
    __atomic_store_n(&oneios_buttons_sink, sink, __ATOMIC_RELEASE);
}

// The ringer switch from somewhere else than a key (a bridge message, when a host has such a control).
void oneios_hid_ringer_set(bool ring) {
    oneios_buttons_mask = ring ? oneios_buttons_mask | ONEIOS_BUTTON_RINGER : oneios_buttons_mask & ~(uint32_t)ONEIOS_BUTTON_RINGER;
    oneios_buttons_publish();
}

static bool oneios_has_side_keys(const uint8_t *keys, unsigned size) {
    return input_bit(keys, size, ONEIOS_KEY_POWER) || input_bit(keys, size, ONEIOS_KEY_VOLUMEUP) ||
           input_bit(keys, size, ONEIOS_KEY_VOLUMEDOWN);
}

// The live head pose (xnuhost's virtio_input.c, xh_virtio_input_pose): EV_KEY 0x2e0..0x2e3 are a quaternion's w, x, y, z in
// 16.16, no SYN_REPORT. The four are collected here and published as one sample with the time the last one was read, for the
// pose thread (OneiOSHeadPose.inc, OneiOSHidInput.cpp: another object, so the two functions below are the interface). One
// writer, the input worker; a sequence count makes the sample consistent: odd while written, 2 more for every sample.
// A head pose with a position (xh_virtio_input_pose6, the socket's "XHP2") has three more events in front of the four: EV_KEY
// 0x2e4..0x2e6, the position x, y, z in 1/65536 metre (IOFixed metres; x right, y up, -z ahead). It belongs to the very next
// quaternion; a pose without them is at the position 0. A sample is seven values: w, x, y, z, then the position.
enum { ONEIOS_POSE_CODE = 0x2e0, ONEIOS_POSITION_CODE = 0x2e4, ONEIOS_POSE_VALUES = 7 };

volatile uint32_t oneios_headpose_seq;        // the pose thread waits on this address
static volatile int32_t oneios_headpose_v[ONEIOS_POSE_VALUES];
static volatile uint64_t oneios_headpose_time;

bool oneios_headpose_read(uint32_t *seq, int32_t v[7], uint64_t *time);

// The newest sample; false before the first one, or when it was being written at every try.
bool oneios_headpose_read(uint32_t *seq, int32_t v[7], uint64_t *time) {
    for (unsigned tries = 0; tries < 8; ++tries) {
        const uint32_t before = __atomic_load_n(&oneios_headpose_seq, __ATOMIC_ACQUIRE);
        if (!before) return false;
        if (before & 1) continue;
        for (unsigned i = 0; i < ONEIOS_POSE_VALUES; ++i) v[i] = __atomic_load_n(&oneios_headpose_v[i], __ATOMIC_RELAXED);
        *time = __atomic_load_n(&oneios_headpose_time, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&oneios_headpose_seq, __ATOMIC_RELAXED) == before) {
            *seq = before;
            return true;
        }
    }
    return false;
}

// Component n of a pose: 0 w .. 3 z, 4 .. 6 the position. Out of order: the whole pose is dropped; a w begins a new one, and so
// does the position's x. A w after half a position is dropped with its pose: it would put the head at 0 for one sample.
static void oneios_headpose_key(unsigned n, int32_t value) {
    static int32_t part[ONEIOS_POSE_VALUES];
    static unsigned next;                 // the component that must come; 0: a pose may begin
    static bool placed;                   // the position of the pose being collected is whole
    if (n == 4 || (!n && next < 4 && (next || !placed))) {      // a beginning: nothing of an unfinished one is left
        next = n;
        placed = false;
        part[4] = part[5] = part[6] = 0;
    }
    if (n != next) {
        next = 0;
        placed = false;
        return;
    }
    part[n] = value;
    if (n == 6) {
        next = 0;
        placed = true;
        return;
    }
    if (n != 3) {
        next = n + 1;
        return;
    }
    next = 0;
    placed = false;
    const uint32_t seq = __atomic_load_n(&oneios_headpose_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&oneios_headpose_seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = 0; i < ONEIOS_POSE_VALUES; ++i) __atomic_store_n(&oneios_headpose_v[i], part[i], __ATOMIC_RELAXED);
    __atomic_store_n(&oneios_headpose_time, mach_absolute_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&oneios_headpose_seq, seq + 2, __ATOMIC_RELEASE);
    thread_wakeup((event_t)(uintptr_t)&oneios_headpose_seq);
}

// visionOS's Digital Crown turned (xnuhost.h, XH_CROWN_CODE): EV_KEY 0x2e7, its value the signed count of steps. Not a key
// state: every event counts, 2 too. The sink is the crown device's (OneiOSCrownDevice.cpp); without one the turn is dropped.
enum { ONEIOS_CROWN_CODE = 0x2e7 };
static void (*oneios_crown_sink)(void *, int32_t);
static void *oneios_crown_sink_context;

void oneios_crown_set_sink(void (*sink)(void *, int32_t), void *context) {
    oneios_crown_sink_context = context;
    __atomic_store_n(&oneios_crown_sink, sink, __ATOMIC_RELEASE);
}

// True when the event was one of the buttons' (value 2, the autorepeat of a held key, changes nothing).
static bool oneios_side_key(unsigned code, int32_t value) {
    uint32_t bit;
    if (code >= ONEIOS_POSE_CODE && code < ONEIOS_POSE_CODE + ONEIOS_POSE_VALUES) {
        oneios_headpose_key(code - ONEIOS_POSE_CODE, value);
        return true;
    }
    if (code == ONEIOS_CROWN_CODE) {
        void (*sink)(void *, int32_t) = __atomic_load_n(&oneios_crown_sink, __ATOMIC_ACQUIRE);
        if (sink) sink(oneios_crown_sink_context, value);
        return true;
    }
    switch (code) {
    case ONEIOS_KEY_HOMEPAGE: bit = ONEIOS_BUTTON_HOME; break;
    case ONEIOS_KEY_POWER: bit = ONEIOS_BUTTON_POWER; break;
    case ONEIOS_KEY_VOLUMEUP: bit = ONEIOS_BUTTON_VOLUME_UP; break;
    case ONEIOS_KEY_VOLUMEDOWN: bit = ONEIOS_BUTTON_VOLUME_DOWN; break;
    case ONEIOS_KEY_MUTE:
        if (value == 1) {
            oneios_hid_key_events = oneios_hid_key_events + 1;
            oneios_hid_ringer_set(!(oneios_buttons_mask & ONEIOS_BUTTON_RINGER));
        }
        return true;
    default: return false;
    }
    if (value == 2) return true;
    oneios_hid_key_events = oneios_hid_key_events + 1;
    oneios_buttons_mask = value ? oneios_buttons_mask | bit : oneios_buttons_mask & ~bit;
    oneios_buttons_publish();
    return true;
}
