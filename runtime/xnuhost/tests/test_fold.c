// SPDX-License-Identifier: MIT
// fold.c: which panel of a foldable is lit, from the angle, the panels' power and what they drew; and who is told.
#include "xnuhost.h"
#include <stdio.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static int32_t sent[32];
static unsigned nsent;
void xh_virtio_input_event(xh_virtio *dev, uint16_t type, uint16_t code, int32_t value) { (void)dev; if (type == 3 && code == 0x28 && nsent < 32) sent[nsent++] = value; }
void xh_virtio_input_set_abs(xh_virtio *dev, unsigned axis, int32_t min, int32_t max, int32_t res) { (void)dev; (void)axis; (void)min; (void)max; (void)res; }

static unsigned choose(int angle, int p0, int p1, int d0, int d1, unsigned lit)
{
  const xh_fold_state s = { .angle = angle, .power = { p0, p1 }, .picture = { d0, d1 }, .lit = lit };
  return xh_fold_choose(&s);
}

static unsigned told, told_panel;
static void tell(void *arg, unsigned panel) { (void)arg; told++; told_panel = panel; }

int main(void)
{
  // closed: the cover, whatever the guest says
  CHECK(choose(0, 0, 1, 1, 1, 1) == 0 && choose(499, 0, 1, 1, 1, 1) == 0);
  // one panel on: that one, at any angle but closed
  CHECK(choose(500, 0, 1, 1, 1, 0) == 1 && choose(18000, 1, 0, 1, 1, 0) == 0 && choose(18000, 1, 1, 1, 0, 0) == 0);
  // open and the inner panel shown: it stays when it goes dark before the cover, and not once the hinge is half closed
  CHECK(choose(18000, 1, 0, 1, 1, 1) == 1 && choose(9400, 1, 0, 1, 1, 1) == 0);
  // the inner panel switched on and nothing drawn yet: the cover stays until its first frame
  CHECK(choose(9000, 0, 1, 1, 0, 0) == 0 && choose(9000, 0, 1, 1, 1, 0) == 1);
  // both dark: what was shown
  CHECK(choose(18000, 0, 0, 1, 1, 1) == 1 && choose(3000, 0, 0, 1, 1, 0) == 0);
  // both on: the angle, with 10 degrees in the middle that change nothing
  CHECK(choose(8500, 1, 1, 1, 1, 1) == 0 && choose(8600, 1, 1, 1, 1, 1) == 1 && choose(9400, 1, 1, 1, 1, 0) == 0 && choose(9500, 1, 1, 1, 1, 0) == 1);
  CHECK(choose(12000, -1, -1, 1, 1, 0) == 1 && choose(12000, -1, -1, 1, 0, 0) == 0);      // never told: on

  CHECK(!xh_fold_on() && xh_fold_lit() == 0);
  xh_fold_angle(18000); xh_fold_power(1, true); xh_fold_drawn(1); xh_fold_on_change(tell, NULL);      // no foldable: nothing at all
  CHECK(!told && !nsent && xh_fold_lit() == 0);

  xh_fold_start(400);                                                       // clamped to 180
  xh_fold_on_change(tell, NULL);
  xh_fold_hinge((xh_virtio *)(uintptr_t)0x1000);
  CHECK(xh_fold_on() && nsent == 1 && sent[0] == 18000 && xh_fold_lit() == 0 && xh_fold_any_power());
  xh_fold_drawn(0); xh_fold_drawn(0);
  CHECK(!told);
  xh_fold_power(1, true);
  CHECK(!told);                                                             // on, not drawn
  xh_fold_drawn(1);
  CHECK(told == 1 && told_panel == 1 && xh_fold_lit() == 1);
  xh_fold_power(0, false); xh_fold_power(1, false);
  CHECK(told == 1 && !xh_fold_any_power());                                 // asleep
  xh_fold_angle(-7);
  CHECK(told == 2 && told_panel == 0 && nsent == 2 && sent[1] == 0);
  xh_fold_angle(0);
  CHECK(nsent == 2);                                                        // the same angle is not sent again

  // the angle again for a guest that began to listen after the only report
  #define TICKS(n) do { for (int i = 0; i < (n); i++) xh_fold_tick(); } while (0)
  xh_fold_start(180);
  xh_fold_hinge((xh_virtio *)(uintptr_t)0x1000);
  nsent = 0;
  TICKS(20);
  CHECK(nsent == 0);                                                        // no panel switched on yet
  xh_fold_power(0, true); xh_fold_power(1, true);
  TICKS(4);
  CHECK(nsent == 0);
  TICKS(1);
  CHECK(nsent == 2 && sent[0] == 17800 && sent[1] == 18000);
  TICKS(5);
  CHECK(nsent == 4);
  xh_fold_power(0, false);                                                  // iOS went over to the inner panel
  TICKS(20);
  CHECK(nsent == 4);
  xh_fold_power(1, false); TICKS(20); xh_fold_power(1, true); TICKS(20);     // asleep and awake
  CHECK(nsent == 4);
  xh_fold_power(1, false); xh_fold_power(0, true); TICKS(5);                 // awake on the cover: SpringBoard began anew
  CHECK(nsent == 6);
  xh_fold_angle(0);
  TICKS(20);
  CHECK(nsent == 7 && sent[6] == 0);                                        // closed: the cover is right
  printf("test_fold: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
