// SPDX-License-Identifier: MIT
// OneiOS: the hardware keyboard's decisions and report queue (OneiOSKeyboardDevice.cpp includes it; test_keyboard.c tests
// it on the host). No kernel calls here; the caller holds the lock.
//
// Boot argument asoft-hid-keyboard:
//   0  no keyboard device
//   1  published at the first key pressed (the default on visionOS): until somebody types on a hardware keyboard the guest
//      has none, and its own keyboard on the screen comes up as before
//   2  published with the other devices, at the start: the guest has a hardware keyboard from the beginning
// Without the argument: 1 on visionOS (the device tree's model is a RealityDevice), 0 elsewhere.
enum { ONEIOS_KEYBOARD_OFF = 0, ONEIOS_KEYBOARD_AT_FIRST_KEY = 1, ONEIOS_KEYBOARD_AT_START = 2 };

// The boot keyboard report: modifiers, a reserved byte, six usages.
#define ONEIOS_KEYBOARD_REPORT 8u
#define ONEIOS_KEYBOARD_QUEUE 32u

static bool oneios_keyboard_visionos(const void *model, unsigned size) {
    static const char name[] = "RealityDevice";
    return model && size >= sizeof(name) - 1 && !memcmp(model, name, sizeof(name) - 1);
}

// `given`: the boot argument is there, with `value`; a value out of range is taken as not given.
static unsigned oneios_keyboard_mode(bool given, uint32_t value, bool visionos) {
    if (given && value <= ONEIOS_KEYBOARD_AT_START) return value;
    return visionos ? ONEIOS_KEYBOARD_AT_FIRST_KEY : ONEIOS_KEYBOARD_OFF;
}

struct oneios_keyboard_queue {
    bool wanted;                 // the device is to be there: reports are kept from now on
    unsigned head, count;
    uint32_t merged;             // reports that replaced the newest one of a full queue
    uint8_t report[ONEIOS_KEYBOARD_QUEUE][ONEIOS_KEYBOARD_REPORT];
};

// A report from the transport: true when it was kept. Before the device is wanted, only a report with a key that is not a
// modifier makes it so (xnuhost holds Shift on this device for a trackpad's horizontal scroll: that is nobody typing);
// the report carries the modifiers held, so Shift + a letter as the first keys arrives whole. Each report is the whole
// state of the keys: when the queue is full the newest one is replaced, so the last state (all keys up) is never lost.
static bool oneios_keyboard_push(struct oneios_keyboard_queue *q, const uint8_t *report) {
    if (!q->wanted) {
        bool key = false;
        for (unsigned i = 2; i < ONEIOS_KEYBOARD_REPORT; ++i) key = key || report[i] != 0;
        if (!key) return false;
        q->wanted = true;
    }
    if (q->count == ONEIOS_KEYBOARD_QUEUE) {
        memcpy(q->report[(q->head + q->count - 1) % ONEIOS_KEYBOARD_QUEUE], report, ONEIOS_KEYBOARD_REPORT);
        q->merged++;
        return true;
    }
    memcpy(q->report[(q->head + q->count) % ONEIOS_KEYBOARD_QUEUE], report, ONEIOS_KEYBOARD_REPORT);
    q->count++;
    return true;
}

static bool oneios_keyboard_pop(struct oneios_keyboard_queue *q, uint8_t *report) {
    if (!q->count) return false;
    memcpy(report, q->report[q->head], ONEIOS_KEYBOARD_REPORT);
    q->head = (q->head + 1) % ONEIOS_KEYBOARD_QUEUE;
    q->count--;
    return true;
}
