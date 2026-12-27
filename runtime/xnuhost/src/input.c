// SPDX-License-Identifier: MIT
// Touch and the side keys, read straight from /dev/input/event* as OneOS's root session leaves
// them: zygote and system_server are gone, so there is no InputDispatcher and nothing else reads
// the touchscreen. The devices are not grabbed (EVIOCGRAB): the switch's own Volume Up + Volume
// Down watcher reads the key device beside us (oneos/interface.md, section 6).
//
// Each touch frame goes to the guest with its scan time: an EV_MSC / MSC_TIMESTAMP event before the
// SYN_REPORT whose value is the low 32 bits of the time the kernel stamped the frame with, in counter
// ticks (CNTVCT_EL0, the guest's mach_absolute_time; 19.2 MHz on the S24 Ultra, so the value wraps
// every 223 s). The guest's transport uses it as the HID report's time and for its latency counts
// (kernel/patches/oneios-hosted/hid/README.md, "Latency"). A kernel without that code ignores it.
//
// SYN_DROPPED (the kernel's buffer for this reader overflowed: the input thread did not run for about
// 8 frames) is handled as evdev's documentation says: the events up to the next SYN_REPORT are
// dropped and the device's state is read again (EVIOCGMTSLOTS, EVIOCGKEY). The difference from what
// the guest was last sent goes to it as frames of their own: a lift lost in the drop would otherwise
// leave a finger down in iOS until the next contact in that slot.
//
// While fingers are down the reader counts what it sees and logs one line when the last finger lifts
// (input: touch: ...): the frames and their spacing (the touch IC's report rate), how long after the
// scan the reader got each frame, and, for a touch on a still screen, how long until the guest showed
// its next frame (xh_input_frame_shown, called from the display).
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// ---- the filter of one device's events (portable: tests/test_xnuhost.c) ----------------------------
// Linux's event codes (linux/input-event-codes.h), spelled out so that this part builds on any host.
enum { EV_SYN_ = 0, EV_KEY_ = 1, EV_REL_ = 2, EV_ABS_ = 3, EV_MSC_ = 4, SYN_REPORT_ = 0, SYN_DROPPED_ = 3, MSC_TIMESTAMP_ = 5,
       ABS_X_ = 0, ABS_Y_ = 1, ABS_RX_ = 3, ABS_RY_ = 4, REL_X_ = 0, REL_Y_ = 1, REL_WHEEL_ = 8, BTN_LEFT_ = 0x110, BTN_MIDDLE_ = 0x112,
       KEY_MUTE_ = 113, KEY_VOLUMEDOWN_ = 114, KEY_VOLUMEUP_ = 115, KEY_POWER_ = 116, KEY_WAKEUP_ = 143, KEY_HOMEPAGE_ = 172, BTN_TOUCH_ = 0x14a,
       KEY_LEFTSHIFT_ = 42,
       ABS_MT_SLOT_ = 0x2f, ABS_MT_TOUCH_MAJOR_ = 0x30, ABS_MT_POSITION_X_ = 0x35, ABS_MT_POSITION_Y_ = 0x36,
       ABS_MT_TRACKING_ID_ = 0x39, ABS_MT_PRESSURE_ = 0x3a };
static const uint16_t side_keys[3] = { KEY_VOLUMEDOWN_, KEY_VOLUMEUP_, KEY_POWER_ };

static int64_t last_shown_ns;         // the guest's last frame (CLOCK_MONOTONIC), 0 = none yet
static int64_t down_ns;               // a touch-down on a still screen that waits for its frame, 0 = none
static int64_t down_frame_ns = -1;       // the wait of the last such touch-down, -1 = none measured
static int64_t monotonic_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

// The screen counts as still when the guest showed no frame for this long before a touch-down.
#define STILL_NS 100000000

void xh_input_frame_shown(void)
{
  int64_t now = monotonic_ns(), down = __atomic_load_n(&down_ns, __ATOMIC_ACQUIRE);
  __atomic_store_n(&last_shown_ns, now, __ATOMIC_RELEASE);
  if (down && now >= down && __atomic_compare_exchange_n(&down_ns, &down, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    __atomic_store_n(&down_frame_ns, now - down, __ATOMIC_RELEASE);
}

// rotate=: a position on the panel as it lies in the turned picture (display.c's "XHDO", the helper's projection). The panel
// reports X across its short side and Y down its long one; with the phone turned a quarter counter-clockwise (rotation 1,
// Android's ROTATION_90) the picture's X runs down the panel and its Y runs back across it: X' = y, Y' = x_max - x. Each
// event turns on its own, so the guest's slot state stays whole; the axes' ranges were swapped for it (xh_input_start).
void xh_input_turn(const xh_input_source *s, uint16_t *code, int32_t *value)
{
  const bool x = *code == ABS_MT_POSITION_X_;
  if (!s->rotation || (!x && *code != ABS_MT_POSITION_Y_)) return;
  switch (s->rotation) {
  case 1: if (x) { *code = ABS_MT_POSITION_Y_; *value = s->x_min + s->x_max - *value; } else *code = ABS_MT_POSITION_X_; break;
  case 2: *value = x ? s->x_min + s->x_max - *value : s->y_min + s->y_max - *value; break;
  case 3: if (x) *code = ABS_MT_POSITION_Y_; else { *code = ABS_MT_POSITION_X_; *value = s->y_min + s->y_max - *value; } break;
  }
}

// To the touch device, as the guest's axes are.
static void emit(xh_input_source *s, uint16_t type, uint16_t code, int32_t value)
{
  if (type != EV_SYN_) s->frame_dev = true;
  if (type == EV_ABS_ && code == ABS_MT_SLOT_) s->guest_slot = s->slot = value >= 0 && value < XH_INPUT_SLOTS ? (unsigned)value : XH_INPUT_SLOTS;
  else if (type == EV_ABS_ && code == ABS_MT_TRACKING_ID_ && s->slot < XH_INPUT_SLOTS) {
    if (value >= 0 && s->sent_id[s->slot] < 0) s->began++;
    s->sent_id[s->slot] = value < 0 ? -1 : value;
  } else if (type == EV_ABS_ && s->slot < XH_INPUT_SLOTS) {
    if (code == ABS_MT_POSITION_X_) s->sent_x[s->slot] = value;
    else if (code == ABS_MT_POSITION_Y_) s->sent_y[s->slot] = value;
    else if (code == ABS_MT_TOUCH_MAJOR_) s->sent_major[s->slot] = value;
    else if (code == ABS_MT_PRESSURE_) s->sent_pressure[s->slot] = value;
  } else if (type == EV_KEY_) {
    for (unsigned k = 0; k < 3; k++)
      if (code == side_keys[k]) s->sent_keys = value ? s->sent_keys | 1u << k : s->sent_keys & ~(1u << k);
  }
  xh_virtio_input_event(s->dev, type, code, value);
}

// One of the device's events to the touch device, turned with the picture.
static void send_event(xh_input_source *s, uint16_t type, uint16_t code, int32_t value)
{
  if (type == EV_ABS_ && s->rotation) xh_input_turn(s, &code, &value);
  emit(s, type, code, value);
}

static unsigned contacts(const xh_input_source *s)
{
  unsigned n = 0;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) n += s->sent_id[i] >= 0;
  return n;
}

// ---- the panel as a trackpad (asoft_trackpad.c) ------------------------------------------------------------
xh_virtio *xh_input_mouse;
bool xh_input_mouse_relative;
bool xh_input_trackpad_switchable;
static bool trackpad_on;              // the next gesture is the trackpad's
static int trackpad_speed = 100;

void xh_input_set_trackpad(bool on)
{
  if (__atomic_exchange_n(&trackpad_on, on, __ATOMIC_ACQ_REL) == on) return;
  LOGI("input: the panel is a %s from the next touch", on ? "trackpad" : "touch screen");
  xh_osk_changed();                     // its mode key shows it
}

bool xh_input_trackpad(void) { return __atomic_load_n(&trackpad_on, __ATOMIC_ACQUIRE); }
void xh_input_set_trackpad_speed(int percent) { __atomic_store_n(&trackpad_speed, percent > 0 ? percent : 100, __ATOMIC_RELEASE); }

// The trackpad drives a relative mouse: without one (or with a guest that keeps the absolute pointer) the touches stay touches.
static bool trackpad_usable(const xh_input_source *s) { return s->pad && xh_input_mouse && xh_input_mouse_relative && xh_input_trackpad(); }

static unsigned pad_down(const xh_input_source *s)
{
  unsigned n = 0;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) n += s->tp_id[i] >= 0 && !(s->osk_mask & 1u << i);    // the keyboard's are not the guest's
  return n;
}

// Shift on the keyboard device for a horizontal scroll (the guest has no horizontal wheel).
static void pad_shift(xh_input_source *s, bool down)
{
  s->tp_shift = down;
  if (!xh_input_keyboard || xh_osk_holds(KEY_LEFTSHIFT_)) return;    // Shift held on the screen's keyboard stays its
  xh_virtio_input_event(xh_input_keyboard, EV_KEY_, KEY_LEFTSHIFT_, down);
  xh_virtio_input_event(xh_input_keyboard, EV_SYN_, SYN_REPORT_, 0);
}

// The recognizer's reports to the mouse device: the motion, the buttons that changed, the wheel, one SYN each.
static void pad_send(xh_input_source *s, const xh_tp_report *r, unsigned n)
{
  bool released = false;
  for (unsigned i = 0; i < n; i++) {
    if (r[i].shift != s->tp_shift) pad_shift(s, r[i].shift);
    const uint8_t changed = (uint8_t)(r[i].buttons ^ s->tp_buttons);
    if (!xh_input_mouse || (!r[i].dx && !r[i].dy && !r[i].wheel && !changed)) continue;
    if (r[i].dx) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_X_, r[i].dx);
    if (r[i].dy) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_Y_, r[i].dy);
    for (unsigned b = 0; b < 3; b++)
      if (changed & 1u << b) xh_virtio_input_event(xh_input_mouse, EV_KEY_, (uint16_t)(BTN_LEFT_ + b), (r[i].buttons >> b) & 1);
    if (r[i].wheel) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_WHEEL_, r[i].wheel);
    xh_virtio_input_event(xh_input_mouse, EV_SYN_, SYN_REPORT_, 0);
    s->tp_log.dx += r[i].dx;
    s->tp_log.dy += r[i].dy;
    s->tp_log.wheel += r[i].wheel;
    if (changed & r[i].buttons & 1) s->tp_log.left++;
    if (changed & r[i].buttons & 2) s->tp_log.right++;
    if (changed & ~r[i].buttons & 3) released = true;
    s->tp_buttons = r[i].buttons;
  }
  if (released) xh_osk_click();
}

// Where the finger in slot `i` is, in the guest frame's pixels.
static void pad_pixels(const xh_input_source *s, unsigned i, double *x, double *y)
{
  *x = (double)((int64_t)s->tp_x[i] - s->pad_x0) * s->pad_w / ((double)s->pad_x1 - s->pad_x0 + 1.0);
  *y = (double)((int64_t)s->tp_y[i] - s->pad_y0) * s->pad_h / ((double)s->pad_y1 - s->pad_y0 + 1.0);
}

// One frame of the trackpad's: the contacts in the guest frame's pixels.
static void pad_frame(xh_input_source *s, int64_t time_ns)
{
  xh_tp_finger f[XH_TP_FINGERS];
  unsigned n = 0;
  for (unsigned i = 0; i < XH_INPUT_SLOTS && n < XH_TP_FINGERS; i++) {
    if (s->tp_id[i] < 0 || s->osk_mask & 1u << i) continue;
    f[n].id = s->tp_id[i];
    pad_pixels(s, i, &f[n].x, &f[n].y);
    n++;
  }
  xh_tp_report out[XH_TP_REPORTS];
  xh_trackpad_set_speed(&s->tp, __atomic_load_n(&trackpad_speed, __ATOMIC_ACQUIRE));   // the screen keyboard changes it while running
  pad_send(s, out, xh_trackpad_frame(&s->tp, f, n, time_ns, out));
  if (n || s->tp_log.frames) {          // (a frame of the screen keyboard's fingers alone is none of the trackpad's)
    if (!s->tp_log.frames++) s->tp_log.first_ns = time_ns;
    s->tp_log.last_ns = time_ns;
  }
  if (xh_input_mouse && xh_virtio_input_backlog(xh_input_mouse)) s->tp_log.held++;
  if (xh_input_touch_frame) xh_input_touch_frame();      // the touch boost, as for a direct touch
  xh_frame_touch((uint64_t)time_ns / 1000u);              // frame_path.c
}

// A finished trackpad gesture, one line (as log_gesture's for a direct touch).
static void pad_log(xh_input_source *s)
{
  if (!s->tp_log.frames) return;
  char held[64] = "";
  if (s->tp_log.held) snprintf(held, sizeof held, "; %u frame%s waited for the guest's buffers", s->tp_log.held, s->tp_log.held == 1 ? "" : "s");
  LOGI("input: trackpad: %u frame%s in %lld ms: moved %ld,%ld, wheel %ld, left pressed %u, right %u%s", s->tp_log.frames, s->tp_log.frames == 1 ? "" : "s",
       (long long)((s->tp_log.last_ns - s->tp_log.first_ns) / 1000000), s->tp_log.dx, s->tp_log.dy, s->tp_log.wheel, s->tp_log.left, s->tp_log.right, held);
  memset(&s->tp_log, 0, sizeof s->tp_log);
}

// One of the device's events in the contacts (turned as the guest's axes are).
static void pad_place(xh_input_source *s, uint16_t code, int32_t value)
{
  if (s->rotation) xh_input_turn(s, &code, &value);
  if (code == ABS_MT_SLOT_) s->tp_slot = value >= 0 && value < XH_INPUT_SLOTS ? (unsigned)value : XH_INPUT_SLOTS;
  else if (s->tp_slot >= XH_INPUT_SLOTS) return;
  else if (code == ABS_MT_TRACKING_ID_) s->tp_id[s->tp_slot] = value < 0 ? -1 : value;
  else if (code == ABS_MT_POSITION_X_) s->tp_x[s->tp_slot] = value;
  else if (code == ABS_MT_POSITION_Y_) s->tp_y[s->tp_slot] = value;
  else if (code == ABS_MT_TOUCH_MAJOR_) { s->tp_major[s->tp_slot] = value; s->saw_major = true; }
  else if (code == ABS_MT_PRESSURE_) { s->tp_pressure[s->tp_slot] = value; s->saw_pressure = true; }
}

// A touch event of a source that can be a trackpad: true when it is not for the touch device as it comes (the trackpad takes it, or
// the screen keyboard's filter looks at the frame first). The mode is the one at the gesture's first finger, for the whole gesture.
static bool pad_event(xh_input_source *s, const xh_input_ev *v)
{
  const bool abs = v->type == EV_ABS_, osk = xh_osk_on();
  if (abs) pad_place(s, v->code, v->value);
  if (s->gesture == 0 && abs && v->code == ABS_MT_TRACKING_ID_ && v->value >= 0) {
    s->gesture = trackpad_usable(s) ? 2 : 1;
    // A direct touch after a trackpad one: the guest still has the slot of its last touch.
    if (!osk && s->gesture == 1 && s->guest_slot != s->tp_slot && s->tp_slot < XH_INPUT_SLOTS) send_event(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)s->tp_slot);
  }
  const bool trackpad = s->gesture == 2 || (s->gesture == 0 && trackpad_usable(s));
  if (trackpad) s->tp_frame = true;
  if (osk) s->osk_frame = true;
  return trackpad || osk;
}

// The screen keyboard takes its fingers: the slots that are its own, which stay out of what the guest gets.
static uint32_t osk_filter(xh_input_source *s, int64_t time_ns)
{
  xh_osk_contact c[XH_INPUT_SLOTS];
  unsigned n = 0;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
    if (s->tp_id[i] < 0) continue;
    c[n].slot = i;
    c[n].id = s->tp_id[i];
    pad_pixels(s, i, &c[n].x, &c[n].y);
    n++;
  }
  return xh_osk_touch(s, c, n, time_ns);
}

void xh_input_source_pad(xh_input_source *s, int32_t x_min, int32_t x_max, int32_t y_min, int32_t y_max, unsigned frame_w, unsigned frame_h)
{
  const bool turned = s->rotation & 1;       // the turn swaps the axes (xh_input_turn)
  s->pad_x0 = turned ? y_min : x_min;
  s->pad_x1 = turned ? y_max : x_max;
  s->pad_y0 = turned ? x_min : y_min;
  s->pad_y1 = turned ? x_max : y_max;
  s->pad_w = frame_w;
  s->pad_h = frame_h;
  s->pad = frame_w && frame_h && x_max > x_min && y_max > y_min;
  xh_trackpad_init(&s->tp, frame_w, frame_h, trackpad_speed);
}

void xh_input_trackpad_cancel(xh_input_source *s)
{
  if (!s->pad || (s->gesture != 2 && !s->tp_buttons && !s->tp_shift)) return;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) s->tp_id[i] = -1;
  xh_tp_report out[XH_TP_REPORTS];
  pad_send(s, out, xh_trackpad_cancel(&s->tp, 0, out));
  pad_log(s);
  s->gesture = 0;
  s->tp_frame = false;
}

// The frame's scan time as the guest's counter: the counter now, less the time since the scan.
static uint32_t scan_ticks(int64_t scan_ns, int64_t now_ns, uint64_t now_counter, uint64_t hz)
{
  uint64_t ago = now_ns > scan_ns ? (uint64_t)(now_ns - scan_ns) : 0;
  uint64_t ticks = ago / 1000000000ull * hz + ago % 1000000000ull * hz / 1000000000ull;
  return (uint32_t)(now_counter - ticks);
}

static void log_gesture(xh_input_source *s)
{
  xh_input_timing *t = &s->timing;
  if (!t->frames) return;
  int64_t frame = __atomic_exchange_n(&down_frame_ns, -1, __ATOMIC_ACQ_REL);
  __atomic_store_n(&down_ns, 0, __ATOMIC_RELEASE);
  char shown[80] = "", held[64] = "";
  if (t->still && frame >= 0) snprintf(shown, sizeof shown, "; the guest's next frame %lld.%lld ms after the touch-down", (long long)(frame / 1000000), (long long)(frame / 100000 % 10));
  else if (t->still) snprintf(shown, sizeof shown, "; no guest frame after the touch-down");
  if (t->held) snprintf(held, sizeof held, "; %u frame%s waited for the guest's buffers", t->held, t->held == 1 ? "" : "s");
  int64_t span = t->last_scan_ns - t->first_scan_ns;
  LOGI("input: touch: %u frame%s in %lld ms, %u contact%s, a frame every %lld.%lld..%lld.%lld ms; read %lld/%lld/%lld us after the scan (min/avg/max)%s%s",
       t->frames, t->frames == 1 ? "" : "s", (long long)(span / 1000000), t->began, t->began == 1 ? "" : "s",
       (long long)(t->gap_min_ns / 1000000), (long long)(t->gap_min_ns / 100000 % 10), (long long)(t->gap_max_ns / 1000000), (long long)(t->gap_max_ns / 100000 % 10),
       (long long)(t->read_min_ns / 1000), (long long)(t->read_sum_ns / t->frames / 1000), (long long)(t->read_max_ns / 1000), held, shown);
  memset(t, 0, sizeof *t);
}

// One touch frame was sent: its timing.
static void count_frame(xh_input_source *s, int64_t scan_ns, int64_t now_ns)
{
  xh_input_timing *t = &s->timing;
  if (!t->frames && !contacts(s)) { s->frame_began = s->began; return; }     // no gesture: nothing was down nor is
  if (xh_input_touch_frame) xh_input_touch_frame();
  xh_frame_touch((uint64_t)scan_ns / 1000u);      // frame_path.c
  int64_t read = now_ns > scan_ns ? now_ns - scan_ns : 0;
  if (!t->frames) {
    t->first_scan_ns = scan_ns;
    t->read_min_ns = read;
    t->gap_min_ns = 0;
    // A touch-down on a still screen: the display's next frame is the guest's answer to it.
    int64_t shown = __atomic_load_n(&last_shown_ns, __ATOMIC_ACQUIRE);
    t->still = shown && scan_ns - shown >= STILL_NS;
    __atomic_store_n(&down_frame_ns, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&down_ns, t->still ? scan_ns : 0, __ATOMIC_RELEASE);
  } else {
    int64_t gap = scan_ns - t->last_scan_ns;
    if (t->frames == 1 || gap < t->gap_min_ns) t->gap_min_ns = gap;
    if (gap > t->gap_max_ns) t->gap_max_ns = gap;
  }
  t->last_scan_ns = scan_ns;
  t->frames++;
  t->began += s->began - s->frame_began;
  s->frame_began = s->began;
  t->read_sum_ns += read;
  if (read < t->read_min_ns) t->read_min_ns = read;
  if (read > t->read_max_ns) t->read_max_ns = read;
  if (xh_virtio_input_backlog(s->dev)) t->held++;
  if (!contacts(s)) log_gesture(s);
}

// With the screen keyboard a direct touch goes to the guest from the contacts as the frame left them, less the keyboard's: what
// changed since the guest was last told. Its SYN is the caller's (s->frame_dev: there is something to end).
static void direct_frame(xh_input_source *s, int64_t scan_ns, int64_t now_ns, uint64_t now_counter, uint64_t hz)
{
  int32_t want[XH_INPUT_SLOTS];
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) want[i] = s->osk_mask & 1u << i ? -1 : s->tp_id[i];
  const unsigned before = contacts(s);
  bool reused = false;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {             // the lifts
    if (s->sent_id[i] < 0 || s->sent_id[i] == want[i]) continue;
    emit(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)i);
    emit(s, EV_ABS_, ABS_MT_TRACKING_ID_, -1);
    if (want[i] >= 0) reused = true;
  }
  if (reused) {                                               // a slot with a new contact already: the lifts in a frame of their own
    if (!contacts(s)) emit(s, EV_KEY_, BTN_TOUCH_, 0);
    emit(s, EV_MSC_, MSC_TIMESTAMP_, (int32_t)scan_ticks(scan_ns, now_ns, now_counter, hz));
    emit(s, EV_SYN_, SYN_REPORT_, 0);
  }
  const unsigned held = reused ? contacts(s) : before;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
    if (want[i] < 0) continue;
    const bool fresh = s->sent_id[i] != want[i];
    const bool x = fresh || s->tp_x[i] != s->sent_x[i], y = fresh || s->tp_y[i] != s->sent_y[i];
    const bool major = s->saw_major && (fresh || s->tp_major[i] != s->sent_major[i]);
    const bool pressure = s->saw_pressure && (fresh || s->tp_pressure[i] != s->sent_pressure[i]);
    if (!x && !y && !major && !pressure) continue;
    if (s->guest_slot != i || fresh) emit(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)i);
    if (fresh) emit(s, EV_ABS_, ABS_MT_TRACKING_ID_, want[i]);
    if (x) emit(s, EV_ABS_, ABS_MT_POSITION_X_, s->tp_x[i]);
    if (y) emit(s, EV_ABS_, ABS_MT_POSITION_Y_, s->tp_y[i]);
    if (major) emit(s, EV_ABS_, ABS_MT_TOUCH_MAJOR_, s->tp_major[i]);
    if (pressure) emit(s, EV_ABS_, ABS_MT_PRESSURE_, s->tp_pressure[i]);
  }
  if ((held > 0) != (contacts(s) > 0)) emit(s, EV_KEY_, BTN_TOUCH_, contacts(s) > 0);
  // A finger of the screen keyboard's must not be a touch of the guest's as well (it would click what is behind the keys): said, a few times.
  static unsigned leaks;
  for (unsigned i = 0; i < XH_INPUT_SLOTS && leaks < 10; i++)
    if (s->osk_mask & 1u << i && s->sent_id[i] >= 0) { leaks++; LOGE("input: asoft-osk: a finger on the keyboard (slot %u) was sent to the guest as a touch", i); }
}

// After SYN_DROPPED: what the device holds now, against what the guest was sent.
static void resync(xh_input_source *s, int64_t now_ns, uint64_t now_counter, uint64_t hz)
{
  xh_input_state st;
  s->drops++;
  if (!s->read_state || s->read_state(s, &st)) {
    LOGI("input: %s: events dropped by the kernel (the reader was too slow); the device's state could not be read again", s->name);
    return;
  }
  if (s->pad) {
    // The contacts as they are now; a trackpad gesture under way ends (no click), and the next one starts once every finger is up.
    for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
      s->tp_slot = i;
      pad_place(s, ABS_MT_TRACKING_ID_, st.id[i]);
      if (st.id[i] < 0) continue;
      pad_place(s, ABS_MT_POSITION_X_, st.x[i]);
      pad_place(s, ABS_MT_POSITION_Y_, st.y[i]);
    }
    s->tp_slot = st.slot;
    s->tp_frame = false;
    if (!s->gesture && pad_down(s) && trackpad_usable(s)) s->gesture = 2;    // a finger that landed in the drop: no touch of it
  }
  const bool osk = s->pad && xh_osk_on();
  if (osk) s->osk_mask = osk_filter(s, now_ns);
  if (s->pad && s->gesture == 2) {
    xh_tp_report out[XH_TP_REPORTS];
    pad_send(s, out, xh_trackpad_cancel(&s->tp, pad_down(s), out));
    if (!pad_down(s)) s->gesture = 0;
  }
  if (osk) {
    if (s->gesture != 2) direct_frame(s, now_ns, now_ns, now_counter, hz);
  } else if (s->touch && s->gesture != 2) {
    // Lifts first, in a frame of their own: a slot whose contact ended, or holds another contact now.
    bool lifted = false;
    for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
      if (s->sent_id[i] < 0 || st.id[i] == s->sent_id[i]) continue;
      send_event(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)i);
      send_event(s, EV_ABS_, ABS_MT_TRACKING_ID_, -1);
      lifted = true;
    }
    if (lifted) {
      send_event(s, EV_KEY_, BTN_TOUCH_, contacts(s) > 0);
      send_event(s, EV_MSC_, MSC_TIMESTAMP_, (int32_t)scan_ticks(now_ns, now_ns, now_counter, hz));
      send_event(s, EV_SYN_, SYN_REPORT_, 0);
      count_frame(s, now_ns, now_ns);
    }
    for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
      if (st.id[i] < 0) continue;
      send_event(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)i);
      if (s->sent_id[i] != st.id[i]) send_event(s, EV_ABS_, ABS_MT_TRACKING_ID_, st.id[i]);
      send_event(s, EV_ABS_, ABS_MT_POSITION_X_, st.x[i]);
      send_event(s, EV_ABS_, ABS_MT_POSITION_Y_, st.y[i]);
    }
    send_event(s, EV_ABS_, ABS_MT_SLOT_, (int32_t)st.slot);   // the device's current slot: its next events may not name it
    send_event(s, EV_KEY_, BTN_TOUCH_, contacts(s) > 0);
  }
  for (unsigned k = 0; k < 3; k++)
    if ((st.keys ^ s->sent_keys) & 1u << k) send_event(s, EV_KEY_, side_keys[k], (st.keys >> k) & 1);
  if (s->touch) send_event(s, EV_MSC_, MSC_TIMESTAMP_, (int32_t)scan_ticks(now_ns, now_ns, now_counter, hz));
  send_event(s, EV_SYN_, SYN_REPORT_, 0);
  if (s->touch && s->gesture != 2) count_frame(s, now_ns, now_ns);
  if (s->pad && s->gesture && !pad_down(s)) s->gesture = 0;
  s->frame_dev = s->frame_kbd = false;    // these frames are sent: nothing of them belongs to the next one
  LOGI("input: %s: events dropped by the kernel (the reader was too slow, %u time%s); the state was read again: %u contact%s down", s->name,
       s->drops, s->drops == 1 ? "" : "s", contacts(s), contacts(s) == 1 ? "" : "s");
}

static int32_t within(int32_t v, int32_t max) { return v < 0 ? 0 : v > max ? max : v; }
// A relative step, no farther than limit either way.
static int32_t step(int32_t v, int32_t limit) { return v < -limit ? -limit : v > limit ? limit : v; }

// A position of `s`'s frame on 0..XH_MOUSE_RANGE.
static int32_t pointer_scale(int32_t v, unsigned size)
{
  if (size < 2) return within(v, XH_MOUSE_RANGE);
  return (int32_t)((int64_t)within(v, (int32_t)size - 1) * XH_MOUSE_RANGE / (size - 1));
}

// The pointer's state to the mouse device: the position, the buttons that changed, the wheel, one report.
static void pointer_report(xh_input_source *s)
{
  s->pointer_pending = false;
  if (!xh_input_mouse) return;
  xh_virtio_input_event(xh_input_mouse, EV_ABS_, ABS_RX_, pointer_scale(s->pointer_x, s->frame_width));
  xh_virtio_input_event(xh_input_mouse, EV_ABS_, ABS_RY_, pointer_scale(s->pointer_y, s->frame_height));
  if (xh_input_mouse_relative) {                      // and the motion itself: the guest's cursor crosses its displays
    if (s->pointer_dx) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_X_, s->pointer_dx);
    if (s->pointer_dy) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_Y_, s->pointer_dy);
  }
  s->pointer_dx = s->pointer_dy = 0;
  for (unsigned b = 0; b < 3; b++)
    if ((s->pointer_buttons ^ s->pointer_sent) & 1u << b) xh_virtio_input_event(xh_input_mouse, EV_KEY_, (uint16_t)(BTN_LEFT_ + b), (s->pointer_buttons >> b) & 1);
  s->pointer_sent = s->pointer_buttons;
  if (s->pointer_wheel) xh_virtio_input_event(xh_input_mouse, EV_REL_, REL_WHEEL_, s->pointer_wheel);
  s->pointer_wheel = 0;
  xh_virtio_input_event(xh_input_mouse, EV_SYN_, SYN_REPORT_, 0);
}

void xh_input_source_pointer(xh_input_source *s, unsigned width, unsigned height)
{
  s->mouse = true;
  s->frame_width = width;
  s->frame_height = height;
  s->pointer_x = width ? (int32_t)width / 2 : XH_MOUSE_RANGE / 2;
  s->pointer_y = height ? (int32_t)height / 2 : XH_MOUSE_RANGE / 2;
}

// A pointer event of `s`: true when it was one (taken here).
static bool pointer_event(xh_input_source *s, const xh_input_ev *v)
{
  if (!s->mouse || !xh_input_mouse) return false;
  int32_t max_x = s->frame_width ? (int32_t)s->frame_width - 1 : XH_MOUSE_RANGE, max_y = s->frame_height ? (int32_t)s->frame_height - 1 : XH_MOUSE_RANGE;
  if (v->type == EV_ABS_ && v->code == ABS_X_) {      // a position (the app's socket): the motion is what it moved by
    int32_t to = within(v->value, max_x);
    s->pointer_dx = step(s->pointer_dx + (to - s->pointer_x), XH_MOUSE_RANGE);
    s->pointer_x = to;
  } else if (v->type == EV_ABS_ && v->code == ABS_Y_) {
    int32_t to = within(v->value, max_y);
    s->pointer_dy = step(s->pointer_dy + (to - s->pointer_y), XH_MOUSE_RANGE);
    s->pointer_y = to;
  } else if (v->type == EV_REL_ && v->code == REL_X_) {
    s->pointer_dx = step(s->pointer_dx + step(v->value, XH_MOUSE_RANGE), XH_MOUSE_RANGE);
    s->pointer_x = within(s->pointer_x + step(v->value, XH_MOUSE_RANGE), max_x);
  } else if (v->type == EV_REL_ && v->code == REL_Y_) {
    s->pointer_dy = step(s->pointer_dy + step(v->value, XH_MOUSE_RANGE), XH_MOUSE_RANGE);
    s->pointer_y = within(s->pointer_y + step(v->value, XH_MOUSE_RANGE), max_y);
  }
  else if (v->type == EV_REL_ && v->code == REL_WHEEL_) s->pointer_wheel = step(s->pointer_wheel + step(v->value, 127), 127);
  else if (v->type == EV_KEY_ && v->code >= BTN_LEFT_ && v->code <= BTN_MIDDLE_) {
    uint8_t bit = (uint8_t)(1u << (v->code - BTN_LEFT_));
    s->pointer_buttons = v->value ? (uint8_t)(s->pointer_buttons | bit) : (uint8_t)(s->pointer_buttons & ~bit);
  } else return false;
  s->pointer_pending = true;
  s->frame_kbd = true;
  return true;
}

void xh_input_feed(xh_input_source *s, const xh_input_ev *ev, unsigned n, int64_t now_ns, uint64_t now_counter, uint64_t hz)
{
  for (unsigned e = 0; e < n; e++) {
    const xh_input_ev *v = &ev[e];
    if (s->dropping) {
      if (v->type == EV_SYN_ && v->code == SYN_REPORT_) { s->dropping = false; resync(s, now_ns, now_counter, hz); }
      continue;
    }
    if (v->type == EV_SYN_) {
      if (v->code == SYN_DROPPED_) { s->dropping = true; continue; }
      if (v->code != SYN_REPORT_) continue;
      if (s->pointer_pending) pointer_report(s);
      const bool osk = s->osk_frame;
      s->osk_frame = false;
      if (osk) s->osk_mask = osk_filter(s, v->time_ns);        // its keys are typed before the touches go
      const bool trackpad = s->tp_frame;
      if (trackpad) {
        s->tp_frame = false;
        pad_frame(s, v->time_ns);
      }
      bool clicked = false;                                        // a direct touch ended
      if (osk && !trackpad) {
        const bool down = contacts(s) > 0;
        direct_frame(s, v->time_ns, now_ns, now_counter, hz);
        clicked = down && !contacts(s);
      }
      if (s->pad && s->gesture && !pad_down(s)) {                   // every finger up: the next one picks the mode
        pad_log(s);
        s->gesture = 0;
      }
      // A frame of a keyboard's keys, a pointer's moves or the trackpad's touches alone went to their devices: nothing for this one.
      bool keys_only = (s->frame_kbd || trackpad || osk) && !s->frame_dev;
      s->frame_kbd = s->frame_dev = false;
      if (keys_only) continue;
      if (s->touch) send_event(s, EV_MSC_, MSC_TIMESTAMP_, (int32_t)scan_ticks(v->time_ns, now_ns, now_counter, hz));
      send_event(s, EV_SYN_, SYN_REPORT_, 0);
      if (s->touch && !trackpad) count_frame(s, v->time_ns, now_ns);
      s->frame_dev = false;
      if (clicked) xh_osk_click();
    } else if (v->type == EV_KEY_ && v->code == KEY_WAKEUP_ && !s->keyboard) {      // (a keyboard's own key of that code is its key)
      // The touch IC's own double tap, which it reports while it sleeps with the panel (Samsung's sec_touchscreen in its low-power
      // state: seen on the S25 Ultra, 2026-12-09). The guest is not taught a gesture: while the panel is dark it gets one press
      // and release of the side key, which is how it is woken anyway. Only the press counts (the IC sends the release at once and
      // never a repeat), not with the panel lit (the hook says), and not again within XH_INPUT_WAKE_GAP_NS: a second double tap
      // before the guest has lit the panel would be a second press, which turns the display off again.
      if (!s->wake || v->value != 1 || !xh_input_wake_gesture) continue;
      if (s->wake_ns && now_ns - s->wake_ns < XH_INPUT_WAKE_GAP_NS) continue;
      if (!xh_input_wake_gesture()) continue;
      s->wake_ns = now_ns;
      s->wakes++;
      if (xh_input_power_key) xh_input_power_key();
      send_event(s, EV_KEY_, KEY_POWER_, 1);
      send_event(s, EV_SYN_, SYN_REPORT_, 0);
      send_event(s, EV_KEY_, KEY_POWER_, 0);
      send_event(s, EV_SYN_, SYN_REPORT_, 0);
      LOGI("input: %s: double tap while the panel is dark: the side key pressed and released for the guest (%u so far)", s->name, s->wakes);
    } else if (v->type == EV_MSC_ && v->code == XH_MSC_TRACKPAD && s->control) {
      xh_input_set_trackpad(v->value != 0);
      s->frame_kbd = true;                                        // nothing for the touch device
    } else if (pointer_event(s, v)) {
      continue;
    } else if (s->touch && s->pad && (v->type == EV_ABS_ || (v->type == EV_KEY_ && v->code == BTN_TOUCH_)) && pad_event(s, v)) {
      continue;
    } else if (v->type == EV_KEY_) {
      // The side keys, and the two the guest also takes from a host that has them (OneiOSSideKeys.inc): Home, the ringer.
      bool side = v->code == KEY_VOLUMEDOWN_ || v->code == KEY_VOLUMEUP_ || v->code == KEY_POWER_ || v->code == KEY_MUTE_ || v->code == KEY_HOMEPAGE_;
      side = side || v->code == XH_CROWN_CODE;      // visionOS's crown: its value is a count of steps
      if (side || (s->touch && v->code == BTN_TOUCH_)) send_event(s, EV_KEY_, v->code, v->value);
      else if (xh_input_keyboard && s->keyboard && v->code >= 1 && v->code < 0x100) {
        // A keyboard's key: a report of its own on the keyboard device (the touch frame around it is not held up).
        // A held key's repeats (value 2) are not sent: the guest repeats by itself.
        uint32_t bit = 1u << (v->code % 32), *word = &s->kbd_down[v->code / 32];
        s->frame_kbd = true;
        if (v->value != 2 && (v->value ? !(*word & bit) : (*word & bit))) {
          *word = v->value ? *word | bit : *word & ~bit;
          xh_virtio_input_event(xh_input_keyboard, EV_KEY_, v->code, v->value ? 1 : 0);
          xh_virtio_input_event(xh_input_keyboard, EV_SYN_, SYN_REPORT_, 0);
        }
      }
      if (v->code == KEY_POWER_ && v->value == 1 && xh_input_power_key) xh_input_power_key();
    } else if (v->type == EV_ABS_ && s->touch) {
      if (v->code == ABS_MT_SLOT_ || v->code == ABS_MT_TRACKING_ID_ || v->code == ABS_MT_POSITION_X_ || v->code == ABS_MT_POSITION_Y_ ||
          v->code == ABS_MT_PRESSURE_ || v->code == ABS_MT_TOUCH_MAJOR_)
        send_event(s, EV_ABS_, v->code, v->value);
    }
  }
}

// Called on the side key's press, before the guest has it: the brightness bridge lights a panel iOS left dark.
void (*xh_input_power_key)(void);
xh_virtio *xh_input_keyboard;

unsigned xh_input_keys_up(xh_input_source *s)
{
  unsigned n = 0;
  if (s->tp_buttons || s->tp_shift) n++;
  xh_input_trackpad_cancel(s);
  if (s->pad) xh_osk_release(s);
  if (s->pointer_buttons || s->pointer_sent) {
    s->pointer_buttons = 0;
    pointer_report(s);
    n++;
  }
  for (unsigned code = 1; code < 0x100; code++) {
    uint32_t bit = 1u << (code % 32);
    if (!(s->kbd_down[code / 32] & bit)) continue;
    s->kbd_down[code / 32] &= ~bit;
    if (!xh_input_keyboard) continue;
    xh_virtio_input_event(xh_input_keyboard, EV_KEY_, (uint16_t)code, 0);
    xh_virtio_input_event(xh_input_keyboard, EV_SYN_, SYN_REPORT_, 0);
    n++;
  }
  return n;
}
void (*xh_input_touch_frame)(void);
// Asked at a double tap of a source that has `wake`: true when the panel is dark now, so the tap is to wake the guest.
bool (*xh_input_wake_gesture)(void);
const char *xh_input_wake_name;

void xh_input_source_init(xh_input_source *s, xh_virtio *dev, const char *name, bool touch)
{
  memset(s, 0, sizeof *s);
  s->dev = dev;
  s->touch = touch;
  s->fd = -1;
  snprintf(s->name, sizeof s->name, "%s", name);
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) s->sent_id[i] = s->tp_id[i] = -1;
}

void xh_input_source_turned(xh_input_source *s, unsigned rotation, int32_t x_min, int32_t x_max, int32_t y_min, int32_t y_max)
{
  s->rotation = rotation % 4;
  s->x_min = x_min; s->x_max = x_max;
  s->y_min = y_min; s->y_max = y_max;
}

// How far a touch panel's shape is from the screen's: 1 = the same, more = further. The picture may be turned on the
// panel (a landscape guest on a portrait panel), so the nearer of the two ways counts.
static double shape_distance(unsigned x_span, unsigned y_span, unsigned width, unsigned height)
{
  double touch = (double)x_span / (double)y_span, upright = (double)width / (double)height, turned = (double)height / (double)width;
  double a = touch > upright ? touch / upright : upright / touch, b = touch > turned ? touch / turned : turned / touch;
  return a < b ? a : b;
}

int xh_input_touch_choice(const unsigned *x_span, const unsigned *y_span, unsigned count, unsigned width, unsigned height)
{
  if (count < 2 || !width || !height) return -1;
  int best = -1;
  double nearest = 0;
  for (unsigned i = 0; i < count; i++) {
    if (!x_span[i] || !y_span[i]) continue;
    double d = shape_distance(x_span[i], y_span[i], width, height);
    if (best < 0 || d < nearest) { best = (int)i; nearest = d; }   // a tie keeps the first, the one taken before there was a choice
  }
  return best;
}

#if defined(__linux__)
#include <linux/input.h>
#include <sys/ioctl.h>

#define MAX_DEVICES 8
static unsigned input_rotation;                  // rotate= / 90, from xh_input_set_rotation
static struct pollfd fds[MAX_DEVICES];
static xh_input_source sources[MAX_DEVICES];
static unsigned nfds;
static pthread_t thread;
static volatile bool running;

static bool bit(const unsigned long *bits, unsigned n) { return bits[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long))) & 1; }

// The device's state now, by ioctl (after SYN_DROPPED).
static int read_state(xh_input_source *s, xh_input_state *st)
{
  memset(st, 0, sizeof *st);
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) st->id[i] = -1;
  unsigned long key[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
  if (ioctl(s->fd, EVIOCGKEY(sizeof key), key) < 0) return -1;
  for (unsigned k = 0; k < 3; k++) if (bit(key, side_keys[k])) st->keys |= 1u << k;
  if (!s->touch) return 0;
  struct { uint32_t code; int32_t values[XH_INPUT_SLOTS]; } slots;
  static const unsigned codes[3] = { ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y };
  int32_t *into[3] = { st->id, st->x, st->y };
  for (unsigned c = 0; c < 3; c++) {
    memset(&slots, 0, sizeof slots);
    slots.code = codes[c];
    if (ioctl(s->fd, EVIOCGMTSLOTS(sizeof slots), &slots) < 0) return -1;
    memcpy(into[c], slots.values, sizeof slots.values);
  }
  struct input_absinfo info;
  if (ioctl(s->fd, EVIOCGABS(ABS_MT_SLOT), &info) < 0) return -1;
  st->slot = info.value >= 0 && info.value < XH_INPUT_SLOTS ? (unsigned)info.value : 0;
  for (int i = info.maximum + 1; i >= 0 && i < XH_INPUT_SLOTS; i++) st->id[i] = -1;    // past the device's slots: none
  return 0;
}

static void *input_main(void *arg)
{
  (void)arg;
  while (running) {
    if (poll(fds, nfds, 500) <= 0) continue;
    for (unsigned i = 0; i < nfds; i++) {
      if (!(fds[i].revents & POLLIN)) continue;
      struct input_event ev[64];
      ssize_t n = read(fds[i].fd, ev, sizeof ev);
      if (n <= 0) continue;
      int64_t now_ns = monotonic_ns();
      uint64_t now_counter = xh_timebase_ticks(g_timebase, xh_counter());    // as the guest's mach_absolute_time reads it
      xh_input_ev batch[64];
      unsigned count = (unsigned)(n / (ssize_t)sizeof *ev);
      for (unsigned e = 0; e < count; e++)
        batch[e] = (xh_input_ev){ (int64_t)ev[e].input_event_sec * 1000000000 + (int64_t)ev[e].input_event_usec * 1000, ev[e].type, ev[e].code, ev[e].value };
      xh_input_feed(&sources[i], batch, count, now_ns, now_counter, xh_timebase_ticks(g_timebase, g_info.timebase_hz));
    }
  }
  return NULL;
}

void xh_input_set_rotation(unsigned rotation) { input_rotation = rotation % 4; }

int xh_input_start(xh_virtio *dev, unsigned width, unsigned height)
{
  bool have_touch = false;
  // More than one touchscreen (a folding phone): the one of the screen's shape, see xh_input_touch_choice. The guest's
  // frame is the size of the panel the display helper took, so the inner screen gets the inner panel's touch and the
  // cover screen the cover's. wanted < 0: one touchscreen or none, the first is taken.
  int wanted = -1;
  {
    unsigned event[8], xs[8], ys[8], count = 0;
    for (unsigned i = 0; i < 32 && count < 8; i++) {
      char path[32];
      snprintf(path, sizeof path, "/dev/input/event%u", i);
      int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
      if (fd < 0) continue;
      unsigned long abs[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 }, props[(INPUT_PROP_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
      struct input_absinfo x = { 0 }, y = { 0 };
      if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) >= 0 && bit(abs, ABS_MT_POSITION_X) && bit(abs, ABS_MT_POSITION_Y) &&
          ioctl(fd, EVIOCGPROP(sizeof props), props) >= 0 && bit(props, INPUT_PROP_DIRECT) &&
          !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &x) && !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &y) && x.maximum > x.minimum && y.maximum > y.minimum) {
        event[count] = i; xs[count] = (unsigned)(x.maximum - x.minimum) + 1; ys[count] = (unsigned)(y.maximum - y.minimum) + 1; count++;
      }
      close(fd);
    }
    int choice = xh_input_touch_choice(xs, ys, count, width, height);
    if (choice >= 0) {
      wanted = (int)event[choice];
      LOGI("input: %u touchscreens; the screen is %ux%u: /dev/input/event%d has its shape (%ux%u)", count, width, height, wanted, xs[choice], ys[choice]);
    }
  }
  for (unsigned i = 0; i < 32 && nfds < MAX_DEVICES; i++) {
    char path[32], name[64] = "";
    snprintf(path, sizeof path, "/dev/input/event%u", i);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) continue;
    unsigned long abs[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 }, key[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key);
    ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    bool touch = bit(abs, ABS_MT_POSITION_X) && bit(abs, ABS_MT_POSITION_Y);
    bool keys = bit(key, KEY_VOLUMEDOWN) || bit(key, KEY_VOLUMEUP) || bit(key, KEY_POWER);
    // A keyboard (a USB one, or a Bluetooth one through uhid while a stack runs): its keys go to the keyboard device.
    bool keyboard = xh_input_keyboard && bit(key, KEY_A) && bit(key, KEY_ENTER) && !bit(abs, ABS_MT_POSITION_X);
    // A mouse (relative: the cursor is kept here, in the guest frame's pixels).
    unsigned long rel[(REL_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
    ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
    bool mouse = xh_input_mouse && bit(rel, REL_X) && bit(rel, REL_Y) && bit(key, BTN_LEFT) && !bit(abs, ABS_MT_POSITION_X);
    // One touchscreen: the multitouch device that is the screen itself (INPUT_PROP_DIRECT). The S24 Ultra also has
    // "sec_touchpad", a multitouch pointer device with the same axes: its events went into the same guest device as
    // the screen's (one slot state for two sources) and its ranges replaced the screen's. Not taken.
    if (touch) {
      unsigned long props[(INPUT_PROP_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 };
      bool direct = ioctl(fd, EVIOCGPROP(sizeof props), props) >= 0 && bit(props, INPUT_PROP_DIRECT);
      if (!direct || have_touch || (wanted >= 0 && (int)i != wanted)) {
        LOGI("input: %s \"%s\": multitouch, not taken (%s)", path, name, !direct ? "not the screen: no INPUT_PROP_DIRECT" : have_touch ? "a touchscreen is already taken" : "another screen's touch panel");
        touch = false;
      }
    }
    if (!touch && !keys && !keyboard && !mouse) { close(fd); continue; }
    // Event times on CLOCK_MONOTONIC, for this reader only (the clock is a property of the open file, not of the
    // device): the scan times the guest gets are taken from them.
    int clock = CLOCK_MONOTONIC;
    bool monotonic = ioctl(fd, EVIOCSCLOCKID, &clock) == 0;
    char ranges[160] = "";
    struct input_absinfo x = { 0 }, y = { 0 };
    if (touch) {
      have_touch = true;
      // The guest gets the panel's own coordinate ranges and scales them to its frame.
      static const unsigned axes[] = { ABS_MT_SLOT, ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_PRESSURE, ABS_MT_TOUCH_MAJOR };
      struct input_absinfo slots = { 0 }, major = { 0 }, pressure = { 0 };
      for (unsigned a = 0; a < sizeof axes / sizeof *axes; a++) {
        struct input_absinfo info;
        if (!bit(abs, axes[a]) || ioctl(fd, EVIOCGABS(axes[a]), &info)) continue;
        // A quarter turn (rotate=90/270) swaps the axes: the guest's X is the panel's Y, with its range (xh_input_turn).
        unsigned axis = axes[a];
        if (input_rotation % 2 && axis == ABS_MT_POSITION_X) axis = ABS_MT_POSITION_Y;
        else if (input_rotation % 2 && axis == ABS_MT_POSITION_Y) axis = ABS_MT_POSITION_X;
        xh_virtio_input_set_abs(dev, axis, info.minimum, info.maximum, info.resolution);
        if (axes[a] == ABS_MT_POSITION_X) x = info;
        if (axes[a] == ABS_MT_POSITION_Y) y = info;
        if (axes[a] == ABS_MT_SLOT) slots = info;
        if (axes[a] == ABS_MT_TOUCH_MAJOR) major = info;
        if (axes[a] == ABS_MT_PRESSURE) pressure = info;
      }
      snprintf(ranges, sizeof ranges, " (x %d..%d, y %d..%d, %d slots, major 0..%d, pressure 0..%d%s)", x.minimum, x.maximum, y.minimum,
               y.maximum, slots.maximum + 1, major.maximum, pressure.maximum, monotonic ? "" : "; event times not on CLOCK_MONOTONIC");
    }
    // The double tap (above): only on the touchscreen main names (xh_input_wake_name: the port said touch.wake_gesture=1 and
    // this is its touch.ic_name), and only when that device can report the key at all.
    bool wake = touch && xh_input_wake_name && *xh_input_wake_name && !strcmp(xh_input_wake_name, name) && bit(key, KEY_WAKEUP);
    LOGI("input: %s \"%s\"%s%s%s%s%s%s", path, name, touch ? " touch" : "", ranges, keys ? " keys" : "", keyboard ? " keyboard" : "",
         mouse ? " mouse" : "", wake ? "; its double tap wakes the guest while the panel is dark" : "");
    xh_input_source_init(&sources[nfds], dev, touch ? "touch" : name, touch);
    sources[nfds].wake = wake;
    sources[nfds].keyboard = keyboard;
    if (mouse) xh_input_source_pointer(&sources[nfds], width, height);
    if (touch && input_rotation) {
      xh_input_source_turned(&sources[nfds], input_rotation, x.minimum, x.maximum, y.minimum, y.maximum);
      LOGI("input: the touchscreen's axes are turned by %u degrees with the picture (rotate=)", input_rotation * 90);
    }
    sources[nfds].fd = fd;
    sources[nfds].read_state = read_state;
    if (touch) {
      xh_input_source_pad(&sources[nfds], x.minimum, x.maximum, y.minimum, y.maximum, width, height);
      // Where each slot was last: a new contact at the same spot sends no position.
      xh_input_state st;
      if (!read_state(&sources[nfds], &st)) {
        for (unsigned k = 0; k < XH_INPUT_SLOTS; k++) {
          sources[nfds].tp_slot = k;
          pad_place(&sources[nfds], ABS_MT_POSITION_X_, st.x[k]);
          pad_place(&sources[nfds], ABS_MT_POSITION_Y_, st.y[k]);
        }
        sources[nfds].tp_slot = st.slot;
      }
    }
    fds[nfds++] = (struct pollfd){ .fd = fd, .events = POLLIN };
  }
  if (!nfds) { LOGI("input: no touchscreen, key device, keyboard or mouse under /dev/input"); return 0; }
  running = true;
  return pthread_create(&thread, NULL, input_main, NULL) ? -1 : 0;
}

void xh_input_stop(void)
{
  if (!running) return;
  running = false;
  pthread_join(thread, NULL);
  for (unsigned i = 0; i < nfds; i++) close(fds[i].fd);
}
#else
void xh_input_set_rotation(unsigned rotation) { (void)rotation; }
int xh_input_start(xh_virtio *dev, unsigned width, unsigned height) { (void)dev; (void)width; (void)height; return 0; }
void xh_input_stop(void) {}
#endif
