// SPDX-License-Identifier: MIT
// The on-screen keyboard of a rooted session: see asoft_osk.h.
//
// xh_osk_describe's text, one line each (the helper draws it as it is, in the frame's pixels):
//   asoft-osk 1 <frame width> <frame height> <shown> <trackpad> <style>
//   panel <x> <y> <w> <h>                       shown only
//   key <x> <y> <w> <h> <state> <kind> <label> TAB <upper legend>
//   button <x> <y> <size> <pressed>             hidden only
// state: 0 idle, 1 pressed, 2 latched, 3 locked or on.
#include "asoft_osk.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// The long side of the glass, millimetres (as asoft_trackpad.c's).
#define PANEL_LONG_MM   159.0
#define UNITS            14.5                 // a row's width in key units, as a Magic Keyboard's
#define LOCK_NS    400000000ll                // a second tap this soon after the first locks
#define HOLD_NS    500000000ll                // a modifier held this long was held, not tapped
#define BUTTON_MM         9.0
#define BUTTON_SLOP_MM    2.5

enum { KEY_ESC_ = 1, KEY_BACKSPACE_ = 14, KEY_TAB_ = 15, KEY_ENTER_ = 28, KEY_LEFTCTRL_ = 29, KEY_LEFTSHIFT_ = 42, KEY_RIGHTSHIFT_ = 54,
       KEY_LEFTALT_ = 56, KEY_SPACE_ = 57, KEY_CAPSLOCK_ = 58, KEY_RIGHTCTRL_ = 97, KEY_RIGHTALT_ = 100, KEY_UP_ = 103, KEY_LEFT_ = 105,
       KEY_RIGHT_ = 106, KEY_DOWN_ = 108, KEY_LEFTMETA_ = 125, KEY_RIGHTMETA_ = 126 };

static const uint16_t mod_codes[8] = { KEY_LEFTCTRL_, KEY_LEFTSHIFT_, KEY_LEFTALT_, KEY_LEFTMETA_, KEY_RIGHTCTRL_, KEY_RIGHTSHIFT_,
                                       KEY_RIGHTALT_, KEY_RIGHTMETA_ };

static int mod_of(uint16_t code)
{
  for (int i = 0; i < 8; i++)
    if (mod_codes[i] == code) return i;
  return -1;
}

// ---- the layout --------------------------------------------------------------------------------------
typedef struct { const char *label, *sub; uint16_t code; uint8_t kind; double units; } spec;

#define K(label, sub, code) { label, sub, code, XH_OSK_PLAIN, 1.0 }
static const spec top[] = {
  { "esc", "", KEY_ESC_, XH_OSK_PLAIN, 1.5 },
  K("F1", "", 59), K("F2", "", 60), { "F3", "mission", 61, XH_OSK_MISSION, 1.0 }, { "F4", "spotlight", 62, XH_OSK_SPOTLIGHT, 1.0 },
  K("F5", "", 63), K("F6", "", 64), K("F7", "", 65), K("F8", "", 66), K("F9", "", 67), K("F10", "", 68),
  { "move", "", 0, XH_OSK_MOVE, 1.0 }, { "speed", "speed", 0, XH_OSK_SPEED, 1.0 }, { "mode", "", 0, XH_OSK_MODE, 1.0 },
  { "hide", "", 0, XH_OSK_HIDE, 1.0 },
};
static const spec row1[] = {
  K("`", "~", 41), K("1", "!", 2), K("2", "@", 3), K("3", "#", 4), K("4", "$", 5), K("5", "%", 6), K("6", "^", 7), K("7", "&", 8),
  K("8", "*", 9), K("9", "(", 10), K("0", ")", 11), K("-", "_", 12), K("=", "+", 13), { "delete", "", KEY_BACKSPACE_, XH_OSK_PLAIN, 1.5 },
};
static const spec row2[] = {
  { "tab", "", KEY_TAB_, XH_OSK_PLAIN, 1.5 }, K("Q", "", 16), K("W", "", 17), K("E", "", 18), K("R", "", 19), K("T", "", 20), K("Y", "", 21),
  K("U", "", 22), K("I", "", 23), K("O", "", 24), K("P", "", 25), K("[", "{", 26), K("]", "}", 27), K("\\", "|", 43),
};
static const spec row3[] = {
  { "caps lock", "", KEY_CAPSLOCK_, XH_OSK_CAPS, 1.75 }, K("A", "", 30), K("S", "", 31), K("D", "", 32), K("F", "", 33), K("G", "", 34),
  K("H", "", 35), K("J", "", 36), K("K", "", 37), K("L", "", 38), K(";", ":", 39), K("'", "\"", 40),
  { "return", "", KEY_ENTER_, XH_OSK_PLAIN, 1.75 },
};
static const spec row4[] = {
  { "shift", "⇧", KEY_LEFTSHIFT_, XH_OSK_MOD, 2.25 }, K("Z", "", 44), K("X", "", 45), K("C", "", 46), K("V", "", 47), K("B", "", 48),
  K("N", "", 49), K("M", "", 50), K(",", "<", 51), K(".", ">", 52), K("/", "?", 53),
  { "shift", "⇧", KEY_RIGHTSHIFT_, XH_OSK_MOD, 2.25 },
};
static const spec row5[] = {                  // the arrows (3 units) follow
  { "control", "⌃", KEY_LEFTCTRL_, XH_OSK_MOD, 1.25 }, { "option", "⌥", KEY_LEFTALT_, XH_OSK_MOD, 1.25 },
  { "command", "⌘", KEY_LEFTMETA_, XH_OSK_MOD, 1.5 }, { "", "", KEY_SPACE_, XH_OSK_PLAIN, 5.0 },
  { "command", "⌘", KEY_RIGHTMETA_, XH_OSK_MOD, 1.5 }, { "option", "⌥", KEY_RIGHTALT_, XH_OSK_MOD, 1.0 },
};
#undef K

static void add(xh_osk *o, const spec *s, double x, double y, double w, double h)
{
  if (o->nkeys >= XH_OSK_KEYS) return;
  o->key[o->nkeys++] = (xh_osk_key){ (int16_t)lround(x), (int16_t)lround(y), (int16_t)lround(w), (int16_t)lround(h), s->code, s->kind,
                                     s->label, s->sub };
}

static void row(xh_osk *o, const spec *s, unsigned n, double *x, double y, double h, double unit, double gap)
{
  for (unsigned i = 0; i < n; i++) {
    spec k = s[i];
    if (k.kind == XH_OSK_SPEED) {
      if (!o->has_mode) continue;             // no trackpad to be fast or slow
      k.label = o->speed_label;               // the key says the speed, "speed" above it
    }
    if (k.kind == XH_OSK_MODE && !o->has_mode) { k.kind = XH_OSK_PLAIN; k.label = "F12"; k.code = 88; }
    add(o, &k, *x, y, k.units * unit - gap, h);
    *x += k.units * unit;
  }
}

// The keys' places, at the bottom or the top; the same keys in the same order either way.
static void layout(xh_osk *o)
{
  const unsigned frame_w = o->frame_w, frame_h = o->frame_h;
  o->nkeys = 0;
  const double w = frame_w, gap = round(w * 0.0045), pad = round(w * 0.008);
  const double height = round(frame_h * (frame_w > frame_h ? 0.58 : 0.30));
  const double unit = (w - 2 * pad + gap) / UNITS;
  // 2 pads, the top row (0.62 of a row), four rows, a bottom row of 1.15 (the arrows are halves of it), five gaps.
  const double h = (height - 2 * pad - 5 * gap) / (0.62 + 4 + 1.15);
  o->panel_x = 0;
  o->panel_y = o->at_top ? 0 : (int16_t)(frame_h - height);
  o->panel_w = (int16_t)frame_w;
  o->panel_h = (int16_t)height;
  double y = o->panel_y + pad, x;
#define ROW(r, high) x = pad; row(o, r, sizeof r / sizeof *r, &x, y, high, unit, gap); y += (high) + gap
  // The top row is as wide as the others whatever it holds: its own unit (the speed key is only there with a trackpad).
  double units = 0;
  for (unsigned i = 0; i < sizeof top / sizeof *top; i++) units += top[i].kind == XH_OSK_SPEED && !o->has_mode ? 0 : top[i].units;
  x = pad;
  row(o, top, sizeof top / sizeof *top, &x, y, 0.62 * h, (w - 2 * pad + gap) / units, gap);
  y += 0.62 * h + gap;
  ROW(row1, h);
  ROW(row2, h);
  ROW(row3, h);
  ROW(row4, h);
  x = pad;
  row(o, row5, sizeof row5 / sizeof *row5, &x, y, 1.15 * h, unit, gap);
#undef ROW
  // The arrows, an inverted T of half-height keys at the bottom right.
  const double half = (1.15 * h - gap / 2) / 2, low = y + half + gap / 2;
  const spec left = { "◀", "", KEY_LEFT_, XH_OSK_PLAIN, 1 }, up = { "▲", "", KEY_UP_, XH_OSK_PLAIN, 1 };
  const spec down = { "▼", "", KEY_DOWN_, XH_OSK_PLAIN, 1 }, right = { "▶", "", KEY_RIGHT_, XH_OSK_PLAIN, 1 };
  add(o, &left, x, low, unit - gap, half);
  add(o, &up, x + unit, y, unit - gap, half);
  add(o, &down, x + unit, low, unit - gap, half);
  add(o, &right, x + 2 * unit, low, unit - gap, half);
}

void xh_osk_init(xh_osk *o, unsigned frame_w, unsigned frame_h, bool has_mode)
{
  memset(o, 0, sizeof *o);
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++) o->finger[i].id = -1;
  o->frame_w = frame_w;
  o->frame_h = frame_h;
  o->has_mode = has_mode;
  o->px_per_mm = (frame_w > frame_h ? frame_w : frame_h) / PANEL_LONG_MM;
  xh_osk_set_speed(o, 100);
  layout(o);
  o->button_size = (int16_t)lround(BUTTON_MM * o->px_per_mm);
  o->button_x = (int16_t)(frame_w - o->button_size - lround(3 * o->px_per_mm));
  o->button_y = (int16_t)((frame_h - o->button_size) / 2);     // the right edge, halfway up: macOS's Dock is at the bottom, its menu bar on top
}

void xh_osk_set_speed(xh_osk *o, int percent)
{
  o->speed = percent <= 0 ? 100 : percent < 10 ? 10 : percent > 1000 ? 1000 : percent;
  snprintf(o->speed_label, sizeof o->speed_label, "%d%%", o->speed);
}

// The speed key's steps: the next one above the speed it has, and round to the slowest.
static int next_speed(int percent)
{
  static const int step[] = { 40, 60, 80, 100, 130, 170, 220, 300 };
  for (unsigned i = 0; i < sizeof step / sizeof *step; i++)
    if (step[i] > percent) return step[i];
  return step[0];
}

// ---- the keys ----------------------------------------------------------------------------------------
typedef struct { xh_osk *o; xh_osk_event *ev; unsigned n; unsigned flags; } sink;

static void type(sink *s, uint16_t code, bool down)
{
  if (s->n < XH_OSK_EVENTS) s->ev[s->n++] = (xh_osk_event){ code, down };
  s->flags |= XH_OSK_REDRAW;
}

// The key under a point, or the nearest one within the gap's width of it; -1.
static int key_at(const xh_osk *o, double x, double y)
{
  int best = -1;
  double near = 0.012 * o->frame_w;
  for (unsigned i = 0; i < o->nkeys; i++) {
    const xh_osk_key *k = &o->key[i];
    const double dx = x < k->x ? k->x - x : x > k->x + k->w ? x - (k->x + k->w) : 0;
    const double dy = y < k->y ? k->y - y : y > k->y + k->h ? y - (k->y + k->h) : 0;
    const double d = hypot(dx, dy);
    if (d == 0) return (int)i;
    if (d < near) { near = d; best = (int)i; }
  }
  return best;
}

// The one-shot modifiers go.
static void unlatch(sink *s)
{
  for (unsigned m = 0; m < 8; m++) {
    if (s->o->mod[m].state != XH_OSK_LATCHED) continue;
    s->o->mod[m].state = XH_OSK_OFF;
    type(s, mod_codes[m], false);
  }
}

static void chord_used(xh_osk *o)
{
  for (unsigned m = 0; m < 8; m++)
    if (o->mod[m].state == XH_OSK_HELD) o->mod[m].used = true;
}

// A macro's modifier (Mission Control, Spotlight): pressed around the key unless the user already holds it.
static void macro(sink *s, uint16_t modifier, uint16_t key, bool down)
{
  const int m = mod_of(modifier);
  if (down) {
    if (s->o->mod[m].state == XH_OSK_OFF) type(s, modifier, true);
    type(s, key, true);
  } else {
    type(s, key, false);
    if (s->o->mod[m].state == XH_OSK_OFF) type(s, modifier, false);
  }
}

static void press(sink *s, unsigned slot, int k, int64_t now)
{
  xh_osk *o = s->o;
  const xh_osk_key *key = &o->key[k];
  o->finger[slot].key = (int16_t)k;
  o->finger[slot].used = false;
  s->flags |= XH_OSK_REDRAW;
  if (o->down[k]++) return;                     // a second finger on the same key
  switch (key->kind) {
  case XH_OSK_PLAIN:
    chord_used(o);
    type(s, key->code, true);
    break;
  case XH_OSK_CAPS:
    o->caps = !o->caps;
    type(s, key->code, true);
    break;
  case XH_OSK_MOD: {
    const int m = mod_of(key->code);
    if (o->mod[m].state == XH_OSK_OFF) {
      o->mod[m].state = XH_OSK_HELD;
      o->mod[m].used = false;
      o->mod[m].latched_at = now;               // held since
      o->finger[slot].used = true;              // this finger holds it
      type(s, key->code, true);
    } else if (o->mod[m].state == XH_OSK_LATCHED && now - o->mod[m].latched_at <= LOCK_NS) {
      o->mod[m].state = XH_OSK_LOCKED;
    } else if (o->mod[m].state != XH_OSK_HELD) {
      o->mod[m].state = XH_OSK_OFF;
      type(s, key->code, false);
    }
    break;
  }
  case XH_OSK_MISSION:
    chord_used(o);
    macro(s, KEY_LEFTCTRL_, KEY_UP_, true);
    break;
  case XH_OSK_SPOTLIGHT:
    chord_used(o);
    macro(s, KEY_LEFTMETA_, KEY_SPACE_, true);
    break;
  default: break;                               // the move, mode and hide keys act when let go
  }
}

static void all_up(sink *s)
{
  xh_osk *o = s->o;
  for (unsigned k = 0; k < o->nkeys; k++) {
    if (!o->down[k]) continue;
    o->down[k] = 0;
    const xh_osk_key *key = &o->key[k];
    if (key->kind == XH_OSK_PLAIN || key->kind == XH_OSK_CAPS) type(s, key->code, false);
    else if (key->kind == XH_OSK_MISSION) macro(s, KEY_LEFTCTRL_, KEY_UP_, false);
    else if (key->kind == XH_OSK_SPOTLIGHT) macro(s, KEY_LEFTMETA_, KEY_SPACE_, false);
  }
  for (unsigned m = 0; m < 8; m++) {
    if (o->mod[m].state == XH_OSK_OFF) continue;
    o->mod[m].state = XH_OSK_OFF;
    type(s, mod_codes[m], false);
  }
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++) o->finger[i].key = -1;    // they stay the keyboard's until lifted
  s->flags |= XH_OSK_REDRAW;
}

static void release(sink *s, unsigned slot, int64_t now)
{
  xh_osk *o = s->o;
  const int k = o->finger[slot].key;
  o->finger[slot].key = -1;
  if (k < 0 || !o->down[k]) return;
  s->flags |= XH_OSK_REDRAW;
  const xh_osk_key *key = &o->key[k];
  const int m = key->kind == XH_OSK_MOD ? mod_of(key->code) : -1;
  if (m >= 0 && o->finger[slot].used && o->mod[m].state == XH_OSK_HELD) {      // the finger that held it: a chord, a hold or a tap
    if (o->mod[m].used || now - o->mod[m].latched_at > HOLD_NS) {
      o->mod[m].state = XH_OSK_OFF;
      type(s, key->code, false);
    } else {
      o->mod[m].state = XH_OSK_LATCHED;
      o->mod[m].latched_at = now;
    }
  }
  if (--o->down[k]) return;
  switch (key->kind) {
  case XH_OSK_PLAIN:
    type(s, key->code, false);
    unlatch(s);
    break;
  case XH_OSK_CAPS:
    type(s, key->code, false);
    break;
  case XH_OSK_MISSION:
    macro(s, KEY_LEFTCTRL_, KEY_UP_, false);
    unlatch(s);
    break;
  case XH_OSK_SPOTLIGHT:
    macro(s, KEY_LEFTMETA_, KEY_SPACE_, false);
    unlatch(s);
    break;
  case XH_OSK_MODE:
    s->flags |= XH_OSK_TOGGLE_MODE;
    break;
  case XH_OSK_SPEED:
    xh_osk_set_speed(o, next_speed(o->speed));
    s->flags |= XH_OSK_NEW_SPEED | XH_OSK_REDRAW;
    break;
  case XH_OSK_HIDE:
    all_up(s);
    o->visible = false;
    break;
  case XH_OSK_MOVE:
    o->at_top = !o->at_top;
    layout(o);
    break;
  default: break;
  }
}

static bool inside(double x, double y, int bx, int by, int w, int h) { return x >= bx && x < bx + w && y >= by && y < by + h; }

static void land(sink *s, const xh_osk_contact *c, int64_t now)
{
  xh_osk *o = s->o;
  const unsigned i = c->slot;
  o->finger[i].id = c->id;
  o->finger[i].key = -1;
  o->finger[i].used = o->finger[i].dragged = o->finger[i].button = false;
  o->finger[i].x0 = c->x;
  o->finger[i].y0 = c->y;
  if (o->visible) {
    o->finger[i].owned = inside(c->x, c->y, o->panel_x, o->panel_y, o->panel_w, o->panel_h);
    if (!o->finger[i].owned) return;
    const int k = key_at(o, c->x, c->y);
    if (k >= 0) press(s, i, k, now);
  } else {
    o->finger[i].owned = inside(c->x, c->y, o->button_x, o->button_y, o->button_size, o->button_size);
    if (!o->finger[i].owned) return;
    o->finger[i].button = true;
    o->finger[i].bx = o->button_x;
    o->finger[i].by = o->button_y;
    s->flags |= XH_OSK_REDRAW;
  }
}

static int16_t clamp(double v, int max) { return (int16_t)(v < 0 ? 0 : v > max ? max : lround(v)); }

// The floating button follows a finger that moved past the slop.
static void drag(sink *s, const xh_osk_contact *c)
{
  xh_osk *o = s->o;
  const unsigned i = c->slot;
  const double dx = c->x - o->finger[i].x0, dy = c->y - o->finger[i].y0;
  if (!o->finger[i].dragged && hypot(dx, dy) <= BUTTON_SLOP_MM * o->px_per_mm) return;
  o->finger[i].dragged = true;
  const int16_t x = clamp(o->finger[i].bx + dx, (int)o->frame_w - o->button_size);
  const int16_t y = clamp(o->finger[i].by + dy, (int)o->frame_h - o->button_size);
  if (x == o->button_x && y == o->button_y) return;
  o->button_x = x;
  o->button_y = y;
  s->flags |= XH_OSK_REDRAW;
}

uint32_t xh_osk_frame(xh_osk *o, const xh_osk_contact *c, unsigned nc, int64_t now, xh_osk_event *ev, unsigned *n, unsigned *flags)
{
  sink s = { o, ev, 0, 0 };
  const xh_osk_contact *at[XH_OSK_SLOTS] = { 0 };
  for (unsigned i = 0; i < nc; i++)
    if (c[i].slot < XH_OSK_SLOTS) at[c[i].slot] = &c[i];
  // The lifts first (and contacts replaced in the same frame).
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++) {
    if (o->finger[i].id < 0 || (at[i] && at[i]->id == o->finger[i].id)) continue;
    if (o->finger[i].button) {                  // the floating button: a tap shows the keyboard
      if (!o->finger[i].dragged) o->visible = true;
      s.flags |= XH_OSK_REDRAW;
    } else if (o->finger[i].owned) release(&s, i, now);
    o->finger[i].id = -1;
    o->finger[i].owned = false;
  }
  uint32_t mine = 0;
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++) {
    if (!at[i]) continue;
    if (o->finger[i].id != at[i]->id) land(&s, at[i], now);
    else if (o->finger[i].button && !o->visible) drag(&s, at[i]);
    if (o->finger[i].owned) mine |= 1u << i;
    else chord_used(o);     // a finger on the picture while a modifier is held: it is held, not tapped
  }
  *n = s.n;
  *flags = s.flags;
  return mine;
}

void xh_osk_clicked(xh_osk *o, xh_osk_event *ev, unsigned *n, unsigned *flags)
{
  sink s = { o, ev, 0, 0 };
  chord_used(o);
  unlatch(&s);
  *n = s.n;
  *flags = s.flags;
}

void xh_osk_release_all(xh_osk *o, xh_osk_event *ev, unsigned *n, unsigned *flags)
{
  sink s = { o, ev, 0, 0 };
  all_up(&s);
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++) o->finger[i].button = false;    // their lifts do nothing
  *n = s.n;
  *flags = s.flags;
}

bool xh_osk_key_down(const xh_osk *o, uint16_t code)
{
  const int m = mod_of(code);
  if (m >= 0 && o->mod[m].state != XH_OSK_OFF) return true;
  for (unsigned k = 0; k < o->nkeys; k++)
    if (o->key[k].code == code && o->down[k]) return true;
  return false;
}

// ---- for the helper ----------------------------------------------------------------------------------
static int key_state(const xh_osk *o, unsigned k, bool trackpad)
{
  const xh_osk_key *key = &o->key[k];
  if (key->kind == XH_OSK_MOD) {
    const int st = o->mod[mod_of(key->code)].state;
    return st == XH_OSK_LATCHED ? 2 : st == XH_OSK_LOCKED ? 3 : st == XH_OSK_HELD || o->down[k] ? 1 : 0;
  }
  if (o->down[k]) return 1;
  if ((key->kind == XH_OSK_CAPS && o->caps) || (key->kind == XH_OSK_MODE && trackpad)) return 3;
  return 0;
}

size_t xh_osk_describe(const xh_osk *o, bool trackpad, char *out, size_t size)
{
  size_t n = 0;
#define PUT(...) do { const int w_ = snprintf(out + n, size - n, __VA_ARGS__); if (w_ < 0 || (size_t)w_ >= size - n) return 0; n += (size_t)w_; } while (0)
  if (!size) return 0;
  PUT("asoft-osk 1 %u %u %d %d %c\n", o->frame_w, o->frame_h, o->visible, trackpad, o->style ? o->style : 'c');
  if (o->visible) {
    PUT("panel %d %d %d %d\n", o->panel_x, o->panel_y, o->panel_w, o->panel_h);
    for (unsigned k = 0; k < o->nkeys; k++)
      PUT("key %d %d %d %d %d %d %s\t%s\n", o->key[k].x, o->key[k].y, o->key[k].w, o->key[k].h, key_state(o, k, trackpad), o->key[k].kind,
          o->key[k].label, o->key[k].sub);
  } else {
    bool pressed = false;
    for (unsigned i = 0; i < XH_OSK_SLOTS; i++) pressed |= o->finger[i].id >= 0 && o->finger[i].button;
    PUT("button %d %d %d %d\n", o->button_x, o->button_y, o->button_size, pressed);
  }
#undef PUT
  return n;
}
