// SPDX-License-Identifier: MIT
// The on-screen keyboard of a rooted session (asoft-osk=1): Android's framework is stopped there, so there is no Android keyboard. The layout
// and the keys' behaviour are here, portable and pure (tests/test_asoft_osk.c); the display helper only draws what xh_osk_describe says,
// and input.c keeps the touches that are the keyboard's from the guest and types the keys on the keyboard device.
//
// A Mac's compact layout in the guest frame's pixels: a half-height row (esc, F1..F10 with Mission Control on F3 and Spotlight on F4, a key
// that moves the keyboard to the top and back, the pointer speed and touch/trackpad keys, the hide key) and five rows as on a Magic Keyboard. Hidden, a
// floating button shows it again; it can be dragged.
//
// Modifiers (shift, control, option, command):
//   held with one finger and another key tapped    a chord, as on a keyboard: it is let go when its finger lifts
//   held while a finger is on the picture           held too (option-drag; a move without a click latches nothing)
//   tapped                                          latched: held for the next key or the next click, then let go
//   tapped again within 400 ms                      locked: held until it is tapped once more
//   tapped again later                              let go
// The guest hears a modifier as soon as it is touched, so Command + a click on the panel works.
#ifndef ASOFT_OSK_H
#define ASOFT_OSK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XH_OSK_KEYS     90
#define XH_OSK_SLOTS    16
#define XH_OSK_EVENTS   48             // the most one call makes

enum { XH_OSK_PLAIN, XH_OSK_MOD, XH_OSK_CAPS, XH_OSK_MISSION, XH_OSK_SPOTLIGHT, XH_OSK_MODE, XH_OSK_HIDE, XH_OSK_MOVE, XH_OSK_SPEED };
enum { XH_OSK_OFF, XH_OSK_HELD, XH_OSK_LATCHED, XH_OSK_LOCKED };
// What the engine does with a call's result besides typing: show or hide is in the state; MODE asks for the other touch mode.
enum { XH_OSK_REDRAW = 1, XH_OSK_TOGGLE_MODE = 2, XH_OSK_NEW_SPEED = 4 };     // NEW_SPEED: o->speed changed

typedef struct { int16_t x, y, w, h; uint16_t code; uint8_t kind; const char *label, *sub; } xh_osk_key;   // sub: the upper legend, or ""
typedef struct { uint16_t code; uint8_t down; } xh_osk_event;                                              // a Linux key code
typedef struct { unsigned slot; int32_t id; double x, y; } xh_osk_contact;                                 // the fingers down now

typedef struct {
  unsigned   frame_w, frame_h;
  double     px_per_mm;
  int16_t    panel_x, panel_y, panel_w, panel_h;     // the keyboard's area
  int16_t    button_x, button_y, button_size;        // the floating button, when hidden
  unsigned   nkeys;
  xh_osk_key key[XH_OSK_KEYS];
  bool       visible, caps, has_mode, at_top;        // has_mode: there is a touch/trackpad key; at_top: moved up, off what it hid
  int        speed;                                  // the trackpad's pointer speed in percent, on the speed key (with has_mode)
  char       speed_label[8];
  char       style;                                  // asoft-osk-style: 'a' silver, 'b' black, 'c' glass (the helper's colours)
  struct { uint8_t state; bool used; int64_t latched_at; } mod[8];   // left and right: ctrl, shift, option, command
  uint8_t    down[XH_OSK_KEYS];                      // fingers on each key
  struct { int32_t id; bool owned, button, used, dragged; int16_t key; double x0, y0, bx, by; } finger[XH_OSK_SLOTS];
} xh_osk;

// frame_w x frame_h: the guest frame (the layer space the helper draws in); has_mode: the touch/trackpad key (asoft-trackpad is set).
void     xh_osk_init(xh_osk *o, unsigned frame_w, unsigned frame_h, bool has_mode);
// One frame of the fingers down (all of them). Returns the slots that are the keyboard's (bit per slot: the guest must not see them);
// the keys to type are written to ev (XH_OSK_EVENTS) and counted in *n; *flags gets XH_OSK_REDRAW / XH_OSK_TOGGLE_MODE.
uint32_t xh_osk_frame(xh_osk *o, const xh_osk_contact *c, unsigned nc, int64_t time_ns, xh_osk_event *ev, unsigned *n, unsigned *flags);
// The pointer speed the speed key shows (asoft-trackpad-speed; 0: 100).
void     xh_osk_set_speed(xh_osk *o, int percent);
// The guest was clicked (a touch or a trackpad click ended): latched modifiers are let go.
void     xh_osk_clicked(xh_osk *o, xh_osk_event *ev, unsigned *n, unsigned *flags);
// Everything held is let go (the input source went away).
void     xh_osk_release_all(xh_osk *o, xh_osk_event *ev, unsigned *n, unsigned *flags);
// Whether the keyboard holds this key code down on the guest now (a modifier held, latched or locked).
bool     xh_osk_key_down(const xh_osk *o, uint16_t code);
// The state for the helper, as text: see docs in asoft_osk.c. Returns the length (0 when it does not fit).
size_t   xh_osk_describe(const xh_osk *o, bool trackpad, char *out, size_t size);
#endif
