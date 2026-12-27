// SPDX-License-Identifier: MIT
// asoft_osk.c on the build host: the layout, the keys, the modifiers, the floating button. With an argument (WxH) it prints the layout
// and the state for a picture (test_asoft_osk 3120x1440 > layout.txt).
#include "asoft_osk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define MS 1000000ll
static xh_osk o;
static xh_osk_event ev[XH_OSK_EVENTS];
static unsigned nev, flags;
static xh_osk_contact down[XH_OSK_SLOTS];
static bool is_down[XH_OSK_SLOTS];
static int64_t now;
static int32_t next_id;
static char typed[1024];                       // "+30 -30 ": what the last steps typed

static void note(void)
{
  for (unsigned i = 0; i < nev; i++) {
    char t[16];
    snprintf(t, sizeof t, "%c%u ", ev[i].down ? '+' : '-', ev[i].code);
    strncat(typed, t, sizeof typed - strlen(typed) - 1);
  }
}

static bool was(const char *expect)
{
  const bool ok = !strcmp(typed, expect);
  if (!ok) printf("  typed \"%s\", expected \"%s\"\n", typed, expect);
  typed[0] = 0;
  return ok;
}

static uint32_t step(void)
{
  xh_osk_contact c[XH_OSK_SLOTS];
  unsigned n = 0;
  for (unsigned i = 0; i < XH_OSK_SLOTS; i++)
    if (is_down[i]) c[n++] = down[i];
  const uint32_t mine = xh_osk_frame(&o, c, n, now, ev, &nev, &flags);
  now += 30 * MS;
  note();
  return mine;
}

static uint32_t finger(unsigned slot, double x, double y)
{
  if (!is_down[slot]) down[slot] = (xh_osk_contact){ slot, ++next_id, x, y };
  else { down[slot].x = x; down[slot].y = y; }
  is_down[slot] = true;
  return step();
}

static void lift(unsigned slot)
{
  is_down[slot] = false;
  step();
}

static const xh_osk_key *find(uint16_t code, uint8_t kind)
{
  for (unsigned i = 0; i < o.nkeys; i++)
    if (o.key[i].code == code && o.key[i].kind == kind) return &o.key[i];
  printf("no key %u/%u\n", code, kind);
  exit(2);
}

static double cx(const xh_osk_key *k) { return k->x + k->w / 2.0; }
static double cy(const xh_osk_key *k) { return k->y + k->h / 2.0; }
static uint32_t on(unsigned slot, uint16_t code) { const xh_osk_key *k = find(code, XH_OSK_PLAIN); return finger(slot, cx(k), cy(k)); }
static void on_mod(unsigned slot, uint16_t code) { const xh_osk_key *k = find(code, XH_OSK_MOD); finger(slot, cx(k), cy(k)); }
static void tap(uint16_t code) { on(0, code); lift(0); }
static void tap_mod(uint16_t code) { on_mod(0, code); lift(0); }
static void tap_kind(uint8_t kind) { for (unsigned i = 0; i < o.nkeys; i++) if (o.key[i].kind == kind) { finger(0, cx(&o.key[i]), cy(&o.key[i])); lift(0); return; } }

static void fresh(unsigned w, unsigned h, bool mode)
{
  xh_osk_init(&o, w, h, mode);
  memset(is_down, 0, sizeof is_down);
  typed[0] = 0;
  now = 1000 * MS;
}

static void show(void)
{
  finger(0, o.button_x + o.button_size / 2.0, o.button_y + o.button_size / 2.0);
  lift(0);
}

static void test_layout(unsigned w, unsigned h)
{
  fresh(w, h, true);
  CHECK(o.nkeys == 78 && o.nkeys <= XH_OSK_KEYS);
  for (unsigned i = 0; i < o.nkeys; i++) {
    const xh_osk_key *a = &o.key[i];
    CHECK(a->x >= 0 && a->y >= o.panel_y && a->x + a->w <= (int)w && a->y + a->h <= (int)h && a->w > 0 && a->h > 0);
    for (unsigned j = i + 1; j < o.nkeys; j++) {
      const xh_osk_key *b = &o.key[j];
      const bool apart = a->x + a->w <= b->x || b->x + b->w <= a->x || a->y + a->h <= b->y || b->y + b->h <= a->y;
      if (!apart) printf("  %s and %s overlap\n", a->label, b->label);
      CHECK(apart);
    }
  }
  // The rows end where the delete key ends, within a pixel of rounding.
  const xh_osk_key *del = find(14, XH_OSK_PLAIN), *ret = find(28, XH_OSK_PLAIN), *right = find(106, XH_OSK_PLAIN), *esc = find(1, XH_OSK_PLAIN);
  CHECK(abs((del->x + del->w) - (ret->x + ret->w)) <= 2 && abs((del->x + del->w) - (right->x + right->w)) <= 3 && esc->x == find(15, XH_OSK_PLAIN)->x);
  CHECK(o.button_x + o.button_size <= (int)w && o.button_y + o.button_size <= (int)h);
  // It starts at the right edge, halfway up: not over the Dock (bottom) nor the menu bar (top).
  CHECK(o.button_x + o.button_size >= (int)w - 4 * o.px_per_mm && abs(o.button_y + o.button_size / 2 - (int)h / 2) <= 1);
}

static void test_typing(void)
{
  fresh(3120, 1440, true);
  CHECK(!o.visible);
  // Hidden: a finger elsewhere is the guest's, also over the keyboard's area; the button is the keyboard's, and a tap shows it.
  CHECK(finger(0, 1500, 1200) == 0);
  lift(0);
  CHECK(finger(0, o.button_x + 10, o.button_y + 10) == 1);
  lift(0);
  CHECK(o.visible && (flags & XH_OSK_REDRAW) && was(""));
  // A key: down when touched, up when lifted; the slot is the keyboard's.
  CHECK(on(0, 30) == 1);
  CHECK(was("+30 "));
  lift(0);
  CHECK(was("-30 "));
  // Above the keyboard the finger is the guest's, also when it moves over it.
  CHECK(finger(2, 500, 100) == 0 && finger(2, 500, 1300) == 0);
  lift(2);
  CHECK(was(""));
  // Sliding off a key keeps it; two fingers on one key are one press.
  on(0, 30);
  finger(0, 100, 100);
  CHECK(was("+30 "));
  on(1, 30);
  CHECK(was(""));
  lift(0);
  CHECK(was(""));
  lift(1);
  CHECK(was("-30 "));
  // Between two keys: the nearer one; the panel's own margin: nothing, but the keyboard's.
  const xh_osk_key *s = find(31, XH_OSK_PLAIN);
  CHECK(finger(0, s->x + s->w + 3, cy(s)) == 1);
  lift(0);
  CHECK(was("+31 -31 "));
}

static void test_modifiers(void)
{
  fresh(3120, 1440, true);
  show();
  // A chord: command held, C twice, command let go.
  on_mod(1, 125);
  tap(46);
  tap(46);
  lift(1);
  CHECK(was("+125 +46 -46 +46 -46 -125 "));
  // A tap latches: down at once, up after the next key.
  tap_mod(42);
  CHECK(was("+42 "));
  CHECK(o.mod[1].state == XH_OSK_LATCHED);
  tap(30);
  CHECK(was("+30 -30 -42 ") && o.mod[1].state == XH_OSK_OFF);
  tap(30);
  CHECK(was("+30 -30 "));
  // Two quick taps lock: it stays for the keys that follow, and the third tap lets it go.
  tap_mod(125);
  tap_mod(125);
  CHECK(was("+125 ") && o.mod[3].state == XH_OSK_LOCKED);
  tap(15);
  tap(15);
  CHECK(was("+15 -15 +15 -15 "));
  now += 1000 * MS;
  tap_mod(125);
  CHECK(was("-125 ") && o.mod[3].state == XH_OSK_OFF);
  // A second tap later than that lets a latched one go.
  tap_mod(29);
  now += 800 * MS;
  tap_mod(29);
  CHECK(was("+29 -29 "));
  // Held long with nothing else: let go on the lift, not latched.
  on_mod(1, 56);
  now += 900 * MS;
  lift(1);
  CHECK(was("+56 -56 "));
  // A click lets a latched one go (command + click); a held one stays and is not latched after.
  tap_mod(125);
  xh_osk_clicked(&o, ev, &nev, &flags);
  note();
  CHECK(was("+125 -125 ") && (flags & XH_OSK_REDRAW));
  on_mod(1, 125);
  xh_osk_clicked(&o, ev, &nev, &flags);
  note();
  lift(1);
  CHECK(was("+125 -125 "));
  // A finger on the picture while command is held: held, not latched, even when nothing was clicked.
  on_mod(1, 125);
  finger(3, 1500, 100);
  finger(3, 1600, 100);
  lift(3);
  lift(1);
  CHECK(was("+125 -125 ") && o.mod[3].state == XH_OSK_OFF);
  // Latched modifiers together.
  tap_mod(125);
  tap_mod(42);
  tap(5);
  CHECK(was("+125 +42 +5 -5 -42 -125 ") || was("+125 +42 +5 -5 -125 -42 "));
}

static void test_special(void)
{
  fresh(3120, 1440, true);
  show();
  tap_kind(XH_OSK_SPOTLIGHT);
  CHECK(was("+125 +57 -57 -125 "));
  tap_kind(XH_OSK_MISSION);
  CHECK(was("+29 +103 -103 -29 "));
  // With command already latched Spotlight does not press it twice, and lets it go after.
  tap_mod(125);
  tap_kind(XH_OSK_SPOTLIGHT);
  CHECK(was("+125 +57 -57 -125 "));
  // Caps lock: its state is shown.
  tap_kind(XH_OSK_CAPS);
  CHECK(was("+58 -58 ") && o.caps);
  tap_kind(XH_OSK_CAPS);
  CHECK(was("+58 -58 ") && !o.caps);
  // The mode key asks for the other mode when let go.
  for (unsigned i = 0; i < o.nkeys; i++)
    if (o.key[i].kind == XH_OSK_MODE) {
      finger(0, cx(&o.key[i]), cy(&o.key[i]));
      CHECK(!(flags & XH_OSK_TOGGLE_MODE));
      lift(0);
      CHECK(flags & XH_OSK_TOGGLE_MODE);
    }
  CHECK(was(""));
  // The speed key: each tap the next step up, round to the slowest; it says the speed and asks for it to be taken.
  CHECK(o.speed == 100 && !strcmp(o.speed_label, "100%"));
  static const int steps[] = { 130, 170, 220, 300, 40, 60, 80, 100 };
  for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
    tap_kind(XH_OSK_SPEED);
    CHECK((flags & XH_OSK_NEW_SPEED) && o.speed == steps[i]);
  }
  xh_osk_set_speed(&o, 150);                     // a speed between two steps goes to the one above
  tap_kind(XH_OSK_SPEED);
  CHECK(o.speed == 170 && !strcmp(o.speed_label, "170%") && was(""));
  xh_osk_set_speed(&o, 0);
  CHECK(o.speed == 100);
  xh_osk_set_speed(&o, 5000);
  CHECK(o.speed == 1000 && !strcmp(o.speed_label, "1000%"));
  // Hide lets everything go, a key still held by another finger too; its lift types nothing and shows nothing.
  tap_mod(42);
  on(1, 30);
  typed[0] = 0;
  tap_kind(XH_OSK_HIDE);
  CHECK(!o.visible && was("-30 -42 "));
  lift(1);
  CHECK(!o.visible && was(""));
  // Without the trackpad there is F12 where the mode key is, and no speed key.
  fresh(3120, 1440, false);
  show();
  CHECK(o.nkeys == 77);
  for (unsigned i = 0; i < o.nkeys; i++) CHECK(o.key[i].kind != XH_OSK_SPEED && o.key[i].kind != XH_OSK_MODE);
  tap(88);
  CHECK(was("+88 -88 "));
  // Release all.
  on_mod(1, 29);
  on(2, 44);
  typed[0] = 0;
  xh_osk_release_all(&o, ev, &nev, &flags);
  note();
  CHECK(was("-44 -29 "));
  lift(1);
  lift(2);
  CHECK(was("") && o.visible);
  on_mod(1, 29);
  CHECK(xh_osk_key_down(&o, 29) && !xh_osk_key_down(&o, 42));
  lift(1);
  tap_mod(42);
  CHECK(xh_osk_key_down(&o, 42));
}

static void test_move(void)
{
  fresh(3120, 1440, true);
  show();
  const int bottom = o.panel_y;
  tap_kind(XH_OSK_MOVE);
  CHECK(o.at_top && o.panel_y == 0 && bottom > 0 && was(""));
  CHECK(finger(2, 1500, 1300) == 0);             // below it now: the guest's
  lift(2);
  tap(30);
  CHECK(was("+30 -30 ") && find(30, XH_OSK_PLAIN)->y < bottom);
  tap_kind(XH_OSK_MOVE);
  CHECK(!o.at_top && o.panel_y == bottom);
}

static void test_button(void)
{
  fresh(3120, 1440, true);
  const int x = o.button_x, y = o.button_y;
  finger(0, x + 80, y + 80);
  finger(0, x + 90, y + 85);
  CHECK(o.button_x == x && o.button_y == y);
  finger(0, x - 920, y - 420);
  CHECK(o.button_x == x - 1000 && o.button_y == y - 500);
  lift(0);
  CHECK(!o.visible);                            // dragged: not shown
  finger(0, o.button_x + 5, o.button_y + 5);
  finger(0, -500, 9000);
  CHECK(o.button_x == 0 && o.button_y == 1440 - o.button_size);
  lift(0);
  show();
  CHECK(o.visible);
}

static void test_describe(void)
{
  fresh(3120, 1440, true);
  static char text[16384];
  size_t n = xh_osk_describe(&o, false, text, sizeof text);
  CHECK(n && !strncmp(text, "asoft-osk 1 3120 1440 0 0 c\nbutton ", 33) && !strstr(text, "key "));
  show();
  n = xh_osk_describe(&o, true, text, sizeof text);
  CHECK(n && n < 8000 && strstr(text, "panel 0 ") && strstr(text, "caps lock\t\n") && strstr(text, "command\t⌘\n"));
  CHECK(xh_osk_describe(&o, true, text, 100) == 0 && xh_osk_describe(&o, true, text, 0) == 0);
}

int main(int argc, char **argv)
{
  if (argc > 1) {                               // the picture's input: the shown keyboard with command latched
    unsigned w = 0, h = 0;
    if (sscanf(argv[1], "%ux%u", &w, &h) != 2) return 2;
    fresh(w, h, true);
    static char text[16384];
    xh_osk_describe(&o, true, text, sizeof text);
    fputs(text, stdout);
    fputs("----\n", stdout);
    show();
    tap_mod(125);
    xh_osk_describe(&o, true, text, sizeof text);
    fputs(text, stdout);
    return 0;
  }
  test_layout(3120, 1440);
  test_layout(1560, 720);
  test_layout(1440, 3120);
  test_typing();
  test_modifiers();
  test_special();
  test_move();
  test_button();
  test_describe();
  printf("test_asoft_osk: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
