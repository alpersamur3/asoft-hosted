// SPDX-License-Identifier: MIT
// A foldable guest (product-displays=both): which of its two panels is lit, and the angle of its hinge.
//
// The guest has the cover on virtio-gpu scanout 0 and the inner panel on scanout 1, and one output here: the frame on
// display.sock is always the lit panel's. iOS itself moves between the panels by the angle and switches each on and off; what
// this file knows of that is the kernel's console line for every power request (it names the panel, xh_display_power_panel),
// which panels have drawn, and the angle. The choice from those is xh_fold_choose, a function of its state alone.
//
// The angle comes from the app (XHF1 on input.sock, input_socket.c) or from hinge-start=, and goes to the guest as an absolute
// axis (ABS_MISC, in hundredths of a degree) of the inner panel's virtio-input device, where the guest's driver takes it.
#include "xnuhost.h"
#include <pthread.h>
#include <unistd.h>

#define CLOSED 500                       // below 5 degrees the inner panel cannot be seen
#define HALF   9000                      // both panels on: iOS is between the two, and the angle says which one is looked at
#define BAND   500
#define NUDGE  200                       // how far the angle is moved and back for a guest that has not taken it
#define NUDGE_EVERY 5                    // seconds
enum { EV_SYN_ = 0, EV_ABS_ = 3, ABS_MISC_ = 0x28 };

unsigned xh_fold_choose(const xh_fold_state *s)
{
  if (s->angle < CLOSED) return 0;
  // Not told yet (-1) counts as on: a panel that has drawn and was never switched off is lit.
  const bool cover = s->power[0] != 0 && s->picture[0], inner = s->power[1] != 0 && s->picture[1];
  // Open, the cover is on the back: iOS going to sleep before it knows the angle switches the inner panel off some seconds before the cover.
  if (s->angle >= HALF + BAND && s->picture[1] && s->lit) return 1;
  if (cover != inner) return inner;
  if (!cover) return s->lit;              // both dark (asleep, or between the two): what was shown stays
  if (s->angle >= HALF + BAND) return 1;
  if (s->angle <= HALF - BAND) return 0;
  return s->lit;
}

static struct {
  bool on;                                // set once, before the threads that call the rest
  xh_virtio *hinge;
  pthread_mutex_t lock, apply;            // the state; one change told at a time, in order
  pthread_mutex_t send;                   // the angles go out in the order they were set, a nudge's two together
  bool agreed;                            // iOS has shown the inner panel alone: SpringBoard has the angle
  unsigned waited, nudges;                // seconds open without that, nudges sent
  xh_fold_state s;
  _Atomic unsigned lit;
  _Atomic bool seen[2];
  struct { void (*fn)(void *, unsigned); void *arg; } tell[4];
  unsigned ntell;
} fold = { .lock = PTHREAD_MUTEX_INITIALIZER, .apply = PTHREAD_MUTEX_INITIALIZER, .send = PTHREAD_MUTEX_INITIALIZER };

void xh_fold_start(int start_degrees)
{
  if (start_degrees < 0) start_degrees = 0;
  if (start_degrees > 180) start_degrees = 180;
  fold.s = (xh_fold_state){ .angle = start_degrees * 100, .power = { -1, -1 } };
  fold.lit = 0;
  fold.seen[0] = fold.seen[1] = false;
  fold.ntell = 0;
  fold.hinge = NULL;
  fold.agreed = false;
  fold.waited = fold.nudges = 0;
  fold.on = true;
}

#ifdef XH_HOST_TEST
void xh_fold_stop(void) { fold.on = false; }
#endif

bool xh_fold_on(void) { return fold.on; }
unsigned xh_fold_lit(void) { return fold.lit; }

void xh_fold_on_change(void (*fn)(void *arg, unsigned panel), void *arg)
{
  if (fold.on && fold.ntell < 4) { fold.tell[fold.ntell].fn = fn; fold.tell[fold.ntell++].arg = arg; }
}

static void send_angle(int32_t centidegrees)
{
  if (!fold.hinge) return;
  xh_virtio_input_event(fold.hinge, EV_ABS_, ABS_MISC_, centidegrees);
  xh_virtio_input_event(fold.hinge, EV_SYN_, 0, 0);
}

// Called once a second. locationd gives an angle on only when it changes, and SpringBoard starts listening later than that: in a
// first start 83 s after the one report of 180 degrees (24C69, run 8). It then takes the hinge for closed, lights the cover and
// leaves the Apple logo on the open inner panel. So while the hinge is open and iOS has not gone over to the inner panel alone,
// the angle is moved a little and back. The cover alone lit at an open hinge (SpringBoard started again) begins it anew.
void xh_fold_tick(void)
{
  if (!fold.on || !fold.hinge) return;
  pthread_mutex_lock(&fold.send);
  pthread_mutex_lock(&fold.lock);
  const xh_fold_state s = fold.s;
  if (s.power[0] == 0 && s.power[1] == 1) fold.agreed = true;
  if (s.power[0] == 1 && s.power[1] == 0 && s.angle >= HALF + BAND) fold.agreed = false;
  const bool wait = !fold.agreed && s.angle >= HALF + BAND && s.power[0] == 1;
  fold.waited = wait ? fold.waited + 1 : 0;
  const bool nudge = fold.waited >= NUDGE_EVERY;
  if (nudge) { fold.waited = 0; fold.nudges++; }
  const unsigned n = fold.nudges;
  pthread_mutex_unlock(&fold.lock);
  if (nudge) {
    send_angle(s.angle - NUDGE);
    send_angle(s.angle);
    if (n <= 2 || n % 16 == 0) LOGI("fold: iOS still has the cover on at %d degrees, the angle sent again (%u)", s.angle / 100, n);
  }
  pthread_mutex_unlock(&fold.send);
}

#ifndef XH_HOST_TEST
static void *ticker(void *arg)
{
  (void)arg;
  while (fold.on) { sleep(1); xh_fold_tick(); }
  return NULL;
}
#endif

// The device the angle goes to; it waits there with the start's angle until the guest's driver asks.
void xh_fold_hinge(xh_virtio *dev)
{
  xh_virtio_input_set_abs(dev, ABS_MISC_, 0, XH_FOLD_OPEN, 100);
  fold.hinge = dev;
  send_angle(fold.s.angle);
#ifndef XH_HOST_TEST
  pthread_t thread;
  if (pthread_create(&thread, NULL, ticker, NULL) == 0) pthread_detach(thread);
#endif
}

// The choice made again after a change of the state, and everybody told when it is another panel.
static void settle(const char *why)
{
  pthread_mutex_lock(&fold.apply);
  pthread_mutex_lock(&fold.lock);
  const unsigned was = fold.s.lit, now = xh_fold_choose(&fold.s);
  fold.s.lit = now;
  const xh_fold_state s = fold.s;
  pthread_mutex_unlock(&fold.lock);
  if (now != was) {
    fold.lit = now;
    LOGI("fold: the %s panel is lit now (%s; angle %d.%02d, power cover %d inner %d, drawn cover %d inner %d)", now ? "inner" : "cover", why,
         s.angle / 100, s.angle % 100, s.power[0], s.power[1], s.picture[0], s.picture[1]);
    for (unsigned i = 0; i < fold.ntell; i++) fold.tell[i].fn(fold.tell[i].arg, now);
  }
  pthread_mutex_unlock(&fold.apply);
}

void xh_fold_angle(int32_t centidegrees)
{
  if (!fold.on) return;
  if (centidegrees < 0) centidegrees = 0;
  if (centidegrees > XH_FOLD_OPEN) centidegrees = XH_FOLD_OPEN;
  pthread_mutex_lock(&fold.send);
  pthread_mutex_lock(&fold.lock);
  const int32_t was = fold.s.angle;
  fold.s.angle = centidegrees;
  pthread_mutex_unlock(&fold.lock);
  if (was != centidegrees) send_angle(centidegrees);
  pthread_mutex_unlock(&fold.send);
  if (was == centidegrees) return;
  // one line when the hinge leaves an end or reaches one, not one per step
  if (was == 0 || was == XH_FOLD_OPEN || centidegrees == 0 || centidegrees == XH_FOLD_OPEN)
    LOGI("fold: hinge at %d.%02d degrees (from %d.%02d)", centidegrees / 100, centidegrees % 100, was / 100, was % 100);
  settle("angle");
}

void xh_fold_power(unsigned panel, bool on)
{
  if (!fold.on || panel > 1) return;
  pthread_mutex_lock(&fold.lock);
  const bool same = fold.s.power[panel] == on;
  fold.s.power[panel] = on;
  pthread_mutex_unlock(&fold.lock);
  if (same) return;
  LOGI("fold: iOS switched the %s panel %s", panel ? "inner" : "cover", on ? "on" : "off");
  settle("power");
}

void xh_fold_drawn(unsigned panel)
{
  if (!fold.on || panel > 1 || fold.seen[panel]) return;
  fold.seen[panel] = true;
  pthread_mutex_lock(&fold.lock);
  fold.s.picture[panel] = true;
  pthread_mutex_unlock(&fold.lock);
  LOGI("fold: first frame on the %s panel", panel ? "inner" : "cover");
  settle("first frame");
}

bool xh_fold_any_power(void)
{
  pthread_mutex_lock(&fold.lock);
  const bool any = fold.s.power[0] != 0 || fold.s.power[1] > 0;      // the cover starts on, the inner panel dark
  pthread_mutex_unlock(&fold.lock);
  return any;
}

bool xh_fold_powered(unsigned panel)
{
  pthread_mutex_lock(&fold.lock);
  const bool on = panel < 2 && fold.s.power[panel] != 0 && fold.s.picture[panel];
  pthread_mutex_unlock(&fold.lock);
  return on;
}
