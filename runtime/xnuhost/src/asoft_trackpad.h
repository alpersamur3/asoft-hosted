// SPDX-License-Identifier: MIT
// The panel as a trackpad (asoft-trackpad=1, input.c): the fingers on the glass become a mouse's motion, buttons and wheel. Portable and pure:
// one frame of fingers in, the mouse reports to send out; the host tests run it as it is (tests/test_asoft_trackpad.c).
//
// The gestures:
//   one finger moves          the pointer moves by what the finger moved (the guest's mouse acceleration on top)
//   one finger taps           a click (press and release, on the lift)
//   tap, then touch and hold  again within 300 ms and 10 mm, still for 180 ms: the left button is held (a drag, until the lift).
//                             Moving sooner only moves the pointer; lifting at once is a second click (a double click)
//   two fingers tap           a right click
//   two fingers move          scroll, along the axis the movement started on; horizontal is Shift + wheel (the guest has no
//                             horizontal wheel)
// A finger more or less in the middle of a gesture never moves the pointer by the jump: two fingers ignore the pointer, and after
// lifting one of them the other does nothing until every finger has lifted.
#ifndef ASOFT_TRACKPAD_H
#define ASOFT_TRACKPAD_H
#include <stdbool.h>
#include <stdint.h>

#define XH_TP_FINGERS 10
#define XH_TP_REPORTS 6                       // the most one frame makes

typedef struct { int32_t id; double x, y; } xh_tp_finger;        // the fingers down now, in the guest frame's pixels
// One report of the mouse: the motion and wheel steps since the last one, the buttons held (1 left, 2 right) and whether Shift is to be
// held on the keyboard with it (a horizontal scroll).
typedef struct { int32_t dx, dy, wheel; uint8_t buttons; bool shift; } xh_tp_report;

typedef struct {
  double   px_per_mm;                         // the frame's pixels in a millimetre of the glass
  double   counts_per_mm;                     // the pointer's speed: counts of a millimetre of finger movement
  // ---- the state ----
  int      state;                             // asoft_trackpad.c's XS_*
  int32_t  id[2];                             // the finger (ONE) or the two (TWO)
  double   x0[2], y0[2], x[2], y[2];          // where each started, and was last
  int64_t  t0;                                // when the gesture started
  bool     moved, tapable, drag_armed;        // drag_armed: a second touch after a tap, waiting to be held
  uint8_t  buttons;                           // held now
  bool     shifted;                           // Shift asked for in the last report
  int      axis;                              // a scroll's axis: 0 not yet, 1 vertical, 2 horizontal
  double   rest_x, rest_y, rest_scroll;       // the parts of a count or a wheel step not yet sent
  bool     tap_known;                         // the last click: when and where, for a double tap
  int64_t  tap_time;
  double   tap_x, tap_y;
} xh_trackpad;

// frame_w x frame_h: the guest frame the finger positions are in; speed_percent: asoft-trackpad-speed (100 = 16 counts a millimetre).
void     xh_trackpad_init(xh_trackpad *t, unsigned frame_w, unsigned frame_h, int speed_percent);
// The pointer's speed from the next frame on, as at init (10..1000 %; 0: 100).
void     xh_trackpad_set_speed(xh_trackpad *t, int speed_percent);
// The fingers down at time_ns (CLOCK_MONOTONIC): the reports to send, in order, into out (XH_TP_REPORTS); their count.
unsigned xh_trackpad_frame(xh_trackpad *t, const xh_tp_finger *f, unsigned n, int64_t time_ns, xh_tp_report *out);
// Let everything go (the client went away, events were lost): a release if something is held, no click. `down` fingers still on the
// glass: the next gesture starts when every finger has lifted.
unsigned xh_trackpad_cancel(xh_trackpad *t, unsigned down, xh_tp_report *out);
#endif
