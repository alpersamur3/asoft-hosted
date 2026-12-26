// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS: a contact that hovers (in range, the tip up) on the touch screen, included by the staged DroidVMVirtioInput.c and NativeHidInput.cpp
// (k20). visionOS's simulation takes its gaze, and with it its pointer and the highlight under it, from the X and Y of
// every digitizer event, touching or not (RSDigitizerToGazeConverter), while only a change of Touch pinches
// (RSDigitizerToHandConverter): a hovering contact is the one absolute way to place visionOS's pointer. The app marks a
// contact with a negative ABS_MT_PRESSURE; a new tracking id clears the mark, so an app that does not know it changes
// nothing. The bits are those of the report's finger byte (FINGER_DESC): 1 tip, 2 confidence, 4 in range.
enum { ONEIOS_HOVER_PRESSURE_CODE = 0x3a, ONEIOS_HOVER_ID = 29 };

// The slot's mark after one of its ABS_MT events (@code), 0 or 1. @tracking: the code is ABS_MT_TRACKING_ID.
static inline int oneios_hover_mark(int mark, unsigned code, int value, int tracking) {
    if (tracking) return 0;
    if (code == ONEIOS_HOVER_PRESSURE_CODE) return value < 0;
    return mark;
}

// A down contact's finger byte: @ranged when the report has the In Range bit (asoft-hid-hover).
static inline unsigned char oneios_finger_byte(int hovers, int ranged) {
    if (!ranged) return 3;
    return hovers ? 6 : 7;
}
