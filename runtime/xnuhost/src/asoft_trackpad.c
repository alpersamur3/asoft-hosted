// SPDX-License-Identifier: MIT
// The panel as a trackpad: see asoft_trackpad.h.
#include "asoft_trackpad.h"
#include <math.h>
#include <string.h>

enum { XS_IDLE, XS_ONE, XS_TWO, XS_TWOUP, XS_OVER };   // OVER: nothing until every finger has lifted

// The long side of the glass, millimetres (the S25 Ultra's; phones are about this): the frame's long side over it is the pixels of a mm.
#define PANEL_LONG_MM   159.0
// The pointer device names no resolution, so macOS takes it for a 400 dpi mouse (IOHIDFamily's default): 16 counts a millimetre
// make a finger on the glass move the pointer as that mouse would on a desk, under macOS's own acceleration.
#define COUNTS_PER_MM    16.0
#define SLOP_MM           1.0                 // a touch that moved less than this is still a tap
#define TAP_NS     230000000ll                // and lasted no longer
#define TWO_TAP_NS 350000000ll
#define STAGGER_NS 150000000ll                // the second finger of a two-finger tap may land this much after the first
#define DOUBLE_NS  300000000ll                // the second touch of a double tap: within this after the click
#define DOUBLE_MM        10.0
#define SCROLL_MM         1.2                 // a wheel step
#define HOLD_NS    180000000ll                // the second touch of a double tap, still this long, drags
#define WHEEL_MAX         127

void xh_trackpad_init(xh_trackpad *t, unsigned frame_w, unsigned frame_h, int speed_percent)
{
  memset(t, 0, sizeof *t);
  const unsigned longest = frame_w > frame_h ? frame_w : frame_h;
  t->px_per_mm = longest ? longest / PANEL_LONG_MM : 20.0;
  xh_trackpad_set_speed(t, speed_percent);
}

void xh_trackpad_set_speed(xh_trackpad *t, int speed_percent)
{
  t->counts_per_mm = COUNTS_PER_MM * (speed_percent > 0 ? speed_percent : 100) / 100.0;
}

typedef struct { xh_tp_report *out; unsigned n; xh_trackpad *t; } sink;

// One report: the motion, the wheel, the buttons and Shift as the state has them now.
static void emit(sink *s, int32_t dx, int32_t dy, int32_t wheel)
{
  if (s->n >= XH_TP_REPORTS) return;
  s->out[s->n++] = (xh_tp_report){ dx, dy, wheel, s->t->buttons, s->t->shifted };
}

static void press(sink *s, uint8_t buttons)
{
  s->t->buttons = buttons;
  emit(s, 0, 0, 0);
}

static void click(sink *s, uint8_t button)
{
  const uint8_t held = s->t->buttons;
  press(s, (uint8_t)(held | button));
  press(s, (uint8_t)(held & ~button));
}

// What a two-finger scroll held is let go: Shift, in a report of its own.
static void unshift(sink *s)
{
  if (!s->t->shifted) return;
  s->t->shifted = false;
  emit(s, 0, 0, 0);
}

static double distance(double ax, double ay, double bx, double by) { return hypot(ax - bx, ay - by); }

static int index_of(const xh_tp_finger *f, unsigned n, int32_t id)
{
  for (unsigned i = 0; i < n; i++)
    if (f[i].id == id) return (int)i;
  return -1;
}

// Keep the fraction, take the whole.
static int32_t whole(double *rest)
{
  const int32_t w = (int32_t)*rest;
  *rest -= w;
  return w;
}

static void start_one(sink *s, const xh_tp_finger *f, int64_t now)
{
  xh_trackpad *t = s->t;
  t->state = XS_ONE;
  t->id[0] = f->id;
  t->x0[0] = t->x[0] = f->x;
  t->y0[0] = t->y[0] = f->y;
  t->t0 = now;
  t->moved = false;
  t->tapable = true;
  t->rest_x = t->rest_y = 0;
  t->drag_armed = t->tap_known && now - t->tap_time <= DOUBLE_NS && distance(f->x, f->y, t->tap_x, t->tap_y) <= DOUBLE_MM * t->px_per_mm;
  t->tap_known = false;
}

static void start_two(xh_trackpad *t, const xh_tp_finger *a, const xh_tp_finger *b, int64_t now, bool tapable)
{
  t->state = XS_TWO;
  t->id[0] = a->id;
  t->id[1] = b->id;
  t->x0[0] = t->x[0] = a->x;
  t->y0[0] = t->y[0] = a->y;
  t->x0[1] = t->x[1] = b->x;
  t->y0[1] = t->y[1] = b->y;
  t->t0 = now;
  t->moved = false;
  t->tapable = tapable;
  t->drag_armed = false;
  t->axis = 0;
  t->rest_scroll = 0;
  t->tap_known = false;
}

static void one_frame(sink *s, const xh_tp_finger *f, int64_t now)
{
  xh_trackpad *t = s->t;
  if (f->id != t->id[0]) {                    // another finger in the same frame: it starts here, and is no tap
    if (t->buttons) press(s, 0);
    start_one(s, f, now);
    t->tapable = false;
    t->moved = true;
    t->drag_armed = false;
    return;
  }
  const double dx = f->x - t->x[0], dy = f->y - t->y[0];
  t->x[0] = f->x;
  t->y[0] = f->y;
  if (t->drag_armed && now - t->t0 >= HOLD_NS) {    // tap, touch again and stay: a drag from where the pointer is
    t->drag_armed = false;
    press(s, 1);
  }
  if (!t->moved) {
    if (distance(f->x, f->y, t->x0[0], t->y0[0]) <= SLOP_MM * t->px_per_mm) return;
    t->moved = true;                          // what it took to get here is not sent: it would arrive as one jump
    t->drag_armed = false;                    // moving before the hold only moves the pointer
  }
  const double scale = t->counts_per_mm / t->px_per_mm;
  t->rest_x += dx * scale;
  t->rest_y += dy * scale;
  const int32_t ix = whole(&t->rest_x), iy = whole(&t->rest_y);
  if (ix || iy) emit(s, ix, iy, 0);
}

static void two_frame(sink *s, const xh_tp_finger *a, const xh_tp_finger *b)
{
  xh_trackpad *t = s->t;
  const double px = (t->x[0] + t->x[1]) / 2, py = (t->y[0] + t->y[1]) / 2;
  t->x[0] = a->x;
  t->y[0] = a->y;
  t->x[1] = b->x;
  t->y[1] = b->y;
  const double mx = (a->x + b->x) / 2, my = (a->y + b->y) / 2;
  double dx = mx - px, dy = my - py;
  if (!t->moved) {
    const double slop = SLOP_MM * t->px_per_mm;
    if (distance(a->x, a->y, t->x0[0], t->y0[0]) <= slop && distance(b->x, b->y, t->x0[1], t->y0[1]) <= slop) return;
    t->moved = true;                          // a pinch moves the fingers too: it is no tap
    dx = mx - (t->x0[0] + t->x0[1]) / 2;
    dy = my - (t->y0[0] + t->y0[1]) / 2;
  }
  bool locked_now = false;
  if (!t->axis) {
    if (fabs(dx) < 1.0 && fabs(dy) < 1.0) return;    // a pinch: the mean did not move
    t->axis = fabs(dx) > fabs(dy) ? 2 : 1;
    if (t->axis == 2) {                       // Shift first, the wheel from the next frame: the keyboard is a device of its own
      t->shifted = true;
      emit(s, 0, 0, 0);
      locked_now = true;
    }
  }
  // The content follows the fingers under macOS's natural scrolling: fingers up (or left) turn the wheel up.
  t->rest_scroll -= (t->axis == 2 ? dx : dy) / (SCROLL_MM * t->px_per_mm);
  if (locked_now) return;
  int32_t steps = whole(&t->rest_scroll);
  steps = steps > WHEEL_MAX ? WHEEL_MAX : steps < -WHEEL_MAX ? -WHEEL_MAX : steps;
  if (!steps) return;
  t->shifted = t->axis == 2;
  emit(s, 0, 0, steps);
}

// A two-finger gesture's end: a right click when both lifted soon and neither moved.
static void two_tap(sink *s, int64_t now)
{
  const xh_trackpad *t = s->t;
  if (t->tapable && !t->moved && now - t->t0 <= TWO_TAP_NS) click(s, 2);
}

unsigned xh_trackpad_frame(xh_trackpad *t, const xh_tp_finger *f, unsigned n, int64_t now, xh_tp_report *out)
{
  sink s = { out, 0, t };
  switch (t->state) {
  case XS_IDLE:
    if (n == 1) start_one(&s, f, now);
    else if (n == 2) start_two(t, &f[0], &f[1], now, true);
    else if (n > 2) t->state = XS_OVER;
    break;
  case XS_ONE:
    if (n == 1) one_frame(&s, f, now);
    else if (n == 0) {
      if (t->buttons) press(&s, 0);                             // the end of a drag
      else if (!t->moved && t->tapable && now - t->t0 <= TAP_NS) {
        click(&s, 1);                                           // a tap; or the second one of a double tap (armed, never moved)
        t->tap_known = true;
        t->tap_time = now;
        t->tap_x = t->x0[0];
        t->tap_y = t->y0[0];
      }
      t->state = XS_IDLE;
    } else if (n == 2) {
      const bool tapable = !t->moved && !t->buttons && t->tapable && now - t->t0 <= STAGGER_NS;
      const int64_t began = t->t0;
      if (t->buttons) press(&s, 0);
      start_two(t, &f[0], &f[1], now, tapable);
      if (tapable) t->t0 = began;
    } else {
      if (t->buttons) press(&s, 0);
      t->state = XS_OVER;
    }
    break;
  case XS_TWO:
    if (n == 2) {
      const int a = index_of(f, n, t->id[0]), b = index_of(f, n, t->id[1]);
      if (a >= 0 && b >= 0) two_frame(&s, &f[a], &f[b]);
      else {
        unshift(&s);
        start_two(t, &f[0], &f[1], now, false);
      }
      break;
    }
    unshift(&s);
    if (n == 0) {
      two_tap(&s, now);
      t->state = XS_IDLE;
    } else if (n == 1) {
      t->state = XS_TWOUP;
      t->id[0] = f[0].id;
      t->x0[0] = f[0].x;
      t->y0[0] = f[0].y;
    } else t->state = XS_OVER;
    break;
  case XS_TWOUP:                                                // one finger of a two-finger gesture still down
    if (n == 0) {
      two_tap(&s, now);
      t->state = XS_IDLE;
    } else if (n == 1) {
      if (f->id != t->id[0] || distance(f->x, f->y, t->x0[0], t->y0[0]) > SLOP_MM * t->px_per_mm) t->tapable = false;
    } else t->state = XS_OVER;
    break;
  default:
    if (n == 0) t->state = XS_IDLE;
    break;
  }
  return s.n;
}

unsigned xh_trackpad_cancel(xh_trackpad *t, unsigned down, xh_tp_report *out)
{
  sink s = { out, 0, t };
  if (t->buttons) press(&s, 0);
  unshift(&s);
  t->drag_armed = t->tap_known = false;
  t->state = down ? XS_OVER : XS_IDLE;
  return s.n;
}
