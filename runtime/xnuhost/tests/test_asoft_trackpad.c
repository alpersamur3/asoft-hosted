// SPDX-License-Identifier: MIT
// asoft_trackpad.c on the build host: each gesture as frames of fingers, the reports it makes.
#include "asoft_trackpad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define MS 1000000ll
static xh_tp_report out[XH_TP_REPORTS];
static int total_dx, total_dy, total_wheel, clicks_left, clicks_right, presses;
static uint8_t last_buttons;
static bool last_shift, any_shift;

static void reset_totals(void)
{
  total_dx = total_dy = total_wheel = clicks_left = clicks_right = presses = 0;
  any_shift = false;
}

static unsigned feed(xh_trackpad *t, const xh_tp_finger *f, unsigned n, int64_t ms)
{
  const unsigned r = xh_trackpad_frame(t, f, n, ms * MS, out);
  for (unsigned i = 0; i < r; i++) {
    total_dx += out[i].dx;
    total_dy += out[i].dy;
    total_wheel += out[i].wheel;
    if ((out[i].buttons & 1) && !(last_buttons & 1)) presses++;
    if (!(out[i].buttons & 1) && (last_buttons & 1)) clicks_left++;
    if (!(out[i].buttons & 2) && (last_buttons & 2)) clicks_right++;
    last_buttons = out[i].buttons;
    last_shift = out[i].shift;
    any_shift |= out[i].shift;
  }
  return r;
}

static unsigned one(xh_trackpad *t, int id, double x, double y, int64_t ms)
{
  const xh_tp_finger f = { id, x, y };
  return feed(t, &f, 1, ms);
}

static unsigned two(xh_trackpad *t, int a, double ax, double ay, int b, double bx, double by, int64_t ms)
{
  const xh_tp_finger f[2] = { { a, ax, ay }, { b, bx, by } };
  return feed(t, f, 2, ms);
}

static unsigned none(xh_trackpad *t, int64_t ms) { return feed(t, NULL, 0, ms); }

static xh_trackpad fresh(void)
{
  xh_trackpad t;
  xh_trackpad_init(&t, 3120, 1440, 100);
  reset_totals();
  last_buttons = 0;
  return t;
}

static void tap(xh_trackpad *t, int id, double x, double y, int64_t ms)
{
  one(t, id, x, y, ms);
  none(t, ms + 60);
}

static void test_tap(void)
{
  xh_trackpad t = fresh();
  CHECK(one(&t, 1, 1000, 700, 0) == 0);
  CHECK(one(&t, 1, 1008, 705, 8) == 0);                   // jitter below the slop: held back
  CHECK(none(&t, 80) == 2 && out[0].buttons == 1 && out[1].buttons == 0 && clicks_left == 1 && total_dx == 0 && total_dy == 0);
  // too long: no click
  t = fresh();
  one(&t, 1, 1000, 700, 0);
  CHECK(none(&t, 600) == 0 && clicks_left == 0);
}

static void test_move(void)
{
  xh_trackpad t = fresh();
  const double per_px = 16.0 / (3120 / 159.0);            // counts of a pixel
  one(&t, 1, 1000, 700, 0);
  one(&t, 1, 1100, 700, 8);                               // past the slop: the whole 100 px
  CHECK(total_dx == (int)(100 * per_px) && total_dy == 0);
  for (int i = 1; i <= 50; i++) one(&t, 1, 1100 + 2 * i, 700 + i, 8 + 8 * i);
  CHECK(abs(total_dx - (int)(200 * per_px)) <= 1 && abs(total_dy - (int)(50 * per_px)) <= 1);   // fractions are kept
  CHECK(none(&t, 600) == 0 && clicks_left == 0);
  // the speed setting
  xh_trackpad_init(&t, 3120, 1440, 200);
  reset_totals();
  one(&t, 1, 0, 0, 0);
  one(&t, 1, 500, 0, 8);
  CHECK(abs(total_dx - (int)(1000 * per_px)) <= 1);
}

static void test_double_tap(void)
{
  // tap, tap: two clicks
  xh_trackpad t = fresh();
  tap(&t, 1, 1000, 700, 0);
  one(&t, 2, 1010, 705, 150);
  none(&t, 200);
  CHECK(clicks_left == 2 && presses == 2 && total_dx == 0);
  // tap, touch again and stay, then move: a drag
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  reset_totals();
  CHECK(one(&t, 2, 1005, 702, 150) == 0 && t.buttons == 0);   // not pressed until it has stayed
  CHECK(one(&t, 2, 1006, 702, 300) == 0 && t.buttons == 0);
  CHECK(one(&t, 2, 1006, 702, 332) == 1 && out[0].buttons == 1 && out[0].dx == 0);
  CHECK(one(&t, 2, 1205, 702, 340) == 1 && out[0].buttons == 1 && out[0].dx > 0);
  one(&t, 2, 1405, 702, 348);
  CHECK(last_buttons == 1);
  CHECK(none(&t, 900) == 1 && out[0].buttons == 0 && presses == 1 && clicks_left == 1);
  // tap, then move at once (finding the next target): the pointer moves, nothing is pressed, then or later
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  reset_totals();
  one(&t, 2, 1005, 702, 150);
  one(&t, 2, 1105, 702, 158);
  one(&t, 2, 1105, 702, 500);
  one(&t, 2, 1205, 702, 508);
  CHECK(presses == 0 && total_dx > 0);
  none(&t, 520);
  // a second touch that stays and lifts: one long click
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  reset_totals();
  one(&t, 2, 1000, 700, 150);
  one(&t, 2, 1000, 700, 400);
  CHECK(none(&t, 900) == 1 && presses == 1 && clicks_left == 1);
  // too late, or too far: a move, not a drag
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  reset_totals();
  one(&t, 2, 1000, 700, 800);
  one(&t, 2, 1200, 700, 808);
  CHECK(presses == 0 && total_dx > 0);
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  reset_totals();
  one(&t, 2, 2000, 700, 150);
  one(&t, 2, 2200, 700, 158);
  CHECK(presses == 0 && total_dx > 0);
}

static void test_two_finger_tap(void)
{
  xh_trackpad t = fresh();
  two(&t, 1, 1000, 700, 2, 1400, 700, 0);
  CHECK(none(&t, 90) == 2 && out[0].buttons == 2 && out[1].buttons == 0 && clicks_right == 1 && clicks_left == 0);
  // the second finger lands a little later, and one lifts before the other
  t = fresh();
  one(&t, 1, 1000, 700, 0);
  two(&t, 1, 1000, 700, 2, 1400, 700, 40);
  CHECK(one(&t, 2, 1400, 700, 100) == 0);
  CHECK(none(&t, 130) == 2 && clicks_right == 1 && clicks_left == 0);
  // too long: nothing
  t = fresh();
  two(&t, 1, 1000, 700, 2, 1400, 700, 0);
  CHECK(none(&t, 500) == 0);
}

static void test_scroll(void)
{
  const double step_px = 1.2 * (3120 / 159.0);
  xh_trackpad t = fresh();
  two(&t, 1, 1000, 500, 2, 1400, 500, 0);
  for (int i = 1; i <= 20; i++) two(&t, 1, 1000 + i, 500 + 10 * i, 2, 1400 + i, 500 + 10 * i, 8 * i);
  CHECK(total_wheel == -(int)(200 / step_px) && total_dx == 0 && total_dy == 0 && !any_shift);
  CHECK(none(&t, 300) == 0 && clicks_right == 0);
  // horizontal: with Shift, which is let go at the end; fingers to the left turn the wheel up
  t = fresh();
  two(&t, 1, 1500, 700, 2, 1900, 700, 0);
  for (int i = 1; i <= 20; i++) two(&t, 1, 1500 - 10 * i, 700, 2, 1900 - 10 * i, 700, 8 * i);
  CHECK(total_wheel == (int)(200 / step_px) && any_shift && last_shift);
  CHECK(none(&t, 300) == 1 && !out[0].shift && out[0].wheel == 0 && !last_shift);
  // the axis is the first one's, however the fingers go on
  t = fresh();
  two(&t, 1, 1000, 500, 2, 1400, 500, 0);
  two(&t, 1, 1000, 540, 2, 1400, 540, 8);
  two(&t, 1, 1300, 540, 2, 1700, 540, 16);
  CHECK(!any_shift);
  none(&t, 200);
  // a pinch is neither a scroll nor a tap
  t = fresh();
  two(&t, 1, 1000, 700, 2, 1400, 700, 0);
  two(&t, 1, 900, 700, 2, 1500, 700, 8);
  CHECK(none(&t, 100) == 0 && total_wheel == 0 && clicks_right == 0);
}

static void test_finger_changes(void)
{
  // one finger moving, a second lands, lifts again: no jump, and the rest of the gesture does nothing
  xh_trackpad t = fresh();
  one(&t, 1, 1000, 700, 0);
  one(&t, 1, 1100, 700, 8);
  reset_totals();
  two(&t, 1, 1100, 700, 2, 2500, 300, 16);
  one(&t, 1, 1100, 700, 24);
  one(&t, 1, 1500, 900, 32);
  CHECK(total_dx == 0 && total_dy == 0 && presses == 0);
  none(&t, 40);
  CHECK(clicks_right == 0 && clicks_left == 0);
  one(&t, 3, 500, 500, 600);
  one(&t, 3, 600, 500, 608);
  CHECK(total_dx > 0);
  // a finger swapped in one frame starts where it is, not by the jump
  t = fresh();
  one(&t, 1, 100, 100, 0);
  one(&t, 1, 200, 100, 8);
  reset_totals();
  one(&t, 2, 3000, 1400, 16);
  CHECK(total_dx == 0 && total_dy == 0);
  one(&t, 2, 3010, 1400, 24);
  CHECK(total_dx > 0 && total_dy == 0);
  none(&t, 40);
  CHECK(clicks_left == 0);
  // a second finger lets a drag go
  t = fresh();
  tap(&t, 1, 1000, 700, 0);
  one(&t, 2, 1000, 700, 150);
  one(&t, 2, 1000, 700, 340);
  one(&t, 2, 1200, 700, 348);
  CHECK(last_buttons == 1);
  two(&t, 2, 1200, 700, 3, 2000, 700, 356);
  CHECK(last_buttons == 0);
  none(&t, 370);
  CHECK(last_buttons == 0);
  // three fingers do nothing
  t = fresh();
  const xh_tp_finger three[3] = { { 1, 0, 0 }, { 2, 100, 0 }, { 3, 200, 0 } };
  CHECK(feed(&t, three, 3, 0) == 0 && one(&t, 1, 500, 500, 8) == 0 && none(&t, 16) == 0);
}

static void test_cancel(void)
{
  xh_trackpad t = fresh();
  tap(&t, 1, 1000, 700, 0);
  one(&t, 2, 1000, 700, 150);
  one(&t, 2, 1000, 700, 340);
  one(&t, 2, 1200, 700, 348);
  CHECK(xh_trackpad_cancel(&t, 1, out) == 1 && out[0].buttons == 0);
  reset_totals();
  CHECK(one(&t, 2, 1600, 700, 356) == 0 && none(&t, 364) == 0);
  one(&t, 4, 100, 100, 600);
  one(&t, 4, 300, 100, 608);
  CHECK(total_dx > 0);
}

int main(void)
{
  test_tap();
  test_move();
  test_double_tap();
  test_two_finger_tap();
  test_scroll();
  test_finger_changes();
  test_cancel();
  printf("test_asoft_trackpad: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
