// SPDX-License-Identifier: MIT
// OneiOS: visionOS's Digital Crown: the decisions, the descriptor and the reports (OneiOSCrownDevice.cpp includes it;
// test_crown.c tests it on the host). No kernel calls here; the caller holds the lock.
//
// Who reads a turn (SurfBoardFramework of visionOS 27.2 24N120, read 2026-12-23, README.md "The Digital Crown"): SurfBoard's
// SFBRealityDialObserver matches HID services with PrimaryUsagePage 0xFF0B, PrimaryUsage 1 and Built-In, takes their Scroll
// events (type 6) only, and reads the integer of ScrollY. Each step moves the immersion by RealityDialStep (0.00375 by
// default), positive up. Nothing else of the event or of the device is read there.
//
// Boot argument asoft-crown: 0 no crown device; 1 one. Without it: on visionOS only.

#define ONEIOS_CROWN_USAGE_PAGE 0xff0bu
#define ONEIOS_CROWN_USAGE 1u
// One input report without an identifier: the wheel, a signed byte.
#define ONEIOS_CROWN_REPORT 1u
// The most steps kept waiting (more than the whole immersion range, 267 steps, several times over).
#define ONEIOS_CROWN_PENDING_MAX 1270

// An application collection of the usage SurfBoard matches, holding Generic Desktop / Wheel, relative: IOHIDEventDriver
// makes a Scroll event of it with the wheel as ScrollY.
static const uint8_t oneios_crown_descriptor[] = {
    0x06, 0x0b, 0xff,       // Usage Page (0xFF0B)
    0x09, 0x01,             // Usage (1)
    0xa1, 0x01,             // Collection (Application)
    0x05, 0x01,             //   Usage Page (Generic Desktop)
    0x09, 0x38,             //   Usage (Wheel)
    0x15, 0x81,             //   Logical Minimum (-127)
    0x25, 0x7f,             //   Logical Maximum (127)
    0x75, 0x08,             //   Report Size (8)
    0x95, 0x01,             //   Report Count (1)
    0x81, 0x06,             //   Input (Data, Variable, Relative)
    0xc0,                   // End Collection
};

static bool oneios_crown_wanted(bool given, uint32_t value, bool visionos) {
    return given ? value != 0 : visionos;
}

struct oneios_crown_queue {
    int32_t pending;        // steps not yet in a report
};

// Steps from the transport: true when something waits to be sent.
static bool oneios_crown_push(struct oneios_crown_queue *q, int32_t steps) {
    const int64_t sum = (int64_t)q->pending + steps;
    q->pending = sum > ONEIOS_CROWN_PENDING_MAX ? ONEIOS_CROWN_PENDING_MAX
        : sum < -ONEIOS_CROWN_PENDING_MAX ? -ONEIOS_CROWN_PENDING_MAX : (int32_t)sum;
    return q->pending != 0;
}

// The next report: as many of the waiting steps as a byte holds. False: nothing waits.
static bool oneios_crown_pop(struct oneios_crown_queue *q, uint8_t *report) {
    if (!q->pending) return false;
    const int32_t v = q->pending > 127 ? 127 : q->pending < -127 ? -127 : q->pending;
    q->pending -= v;
    report[0] = (uint8_t)v;
    return true;
}
