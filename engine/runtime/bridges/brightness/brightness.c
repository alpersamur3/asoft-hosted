// SPDX-License-Identifier: MIT
// The brightness bridge (brightness.h, README.md).
#define _GNU_SOURCE
#include "brightness.h"
#include "bridges/bridges.h"
#include "bridges/port.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/input.h>
#include <sys/ioctl.h>
#else
#define EV_SYN 0
#define EV_REL 2
#define EV_ABS 3
#define SYN_REPORT 0
#define REL_X 0
#define REL_RX 3
#define REL_RY 4
#define ABS_Y 1
#define ABS_Z 2
#define ABS_RX 3
#endif

#define STEP_MS 16u
#define TOUCH_MAX 4u
#define ALS_STALE_MS 3000u                 // no report for this long: the sensor was turned off under us

// ---- the curve ----------------------------------------------------------------------------------

// 12750: the S25 Ultra's panel0-backlight. One UI held it at 209 while it showed 19.1 nits (2026-11-14), about 11 per
// nit: the whole range is some 1170 nits, the outdoor (high-brightness) levels included [I: one point, linear assumed].
// Taken whole, iOS's lowest request (a quarter of the light) lit the panel at 3188, three times One UI's indoor 1033.
uint32_t br_bright_ceiling_by(uint32_t max_brightness, const long *halve, unsigned n)
{
  for (unsigned i = 0; i < n; i++) if ((long)max_brightness == halve[i]) return max_brightness / 2;
  return max_brightness;
}

uint32_t br_bright_ceiling(uint32_t max_brightness)
{
  static const long builtin[] = { 510, 51000, 12750 };
  return br_bright_ceiling_by(max_brightness, builtin, sizeof builtin / sizeof *builtin);
}

// The slider's top for this panel: the port's brightness.halve_at when it has the key (an empty list never halves), else the
// engine's own list.
static uint32_t ceiling_for(uint32_t max_brightness)
{
  long list[4];
  unsigned n = 0;
  br_port_state st = br_port_ints("brightness.halve_at", 2, 1000000, 0, 4, list, &n);
  return st == BR_PORT_SET || st == BR_PORT_EMPTY ? br_bright_ceiling_by(max_brightness, list, n) : br_bright_ceiling(max_brightness);
}

uint32_t br_bright_map(uint32_t level, bool linear, uint32_t floor, uint32_t ceiling)
{
  if (level > BR_BRIGHT_FULL) level = BR_BRIGHT_FULL;
  if (ceiling <= floor) return ceiling;
  uint64_t span = ceiling - floor, x = level;
  uint64_t part = linear ? (span * x + BR_BRIGHT_FULL / 2) / BR_BRIGHT_FULL
                         : (span * x * x + (uint64_t)BR_BRIGHT_FULL * BR_BRIGHT_FULL / 2) / ((uint64_t)BR_BRIGHT_FULL * BR_BRIGHT_FULL);
  return floor + (uint32_t)part;
}

uint32_t br_bright_fade_at(uint32_t from, uint32_t to, uint32_t elapsed_ms, uint32_t fade_ms)
{
  if (!fade_ms || elapsed_ms >= fade_ms) return to;
  int64_t delta = (int64_t)to - (int64_t)from;
  return (uint32_t)((int64_t)from + delta * (int64_t)elapsed_ms / (int64_t)fade_ms);
}

// The level whose squared map is nearest to a node value: where a first fade starts from.
static uint32_t level_of(uint32_t value, uint32_t floor, uint32_t ceiling)
{
  if (ceiling <= floor || value <= floor) return 0;
  if (value >= ceiling) return BR_BRIGHT_FULL;
  uint64_t square = (uint64_t)(value - floor) * BR_BRIGHT_FULL * BR_BRIGHT_FULL / (ceiling - floor), root = 0;
  for (uint64_t bit = 1ull << 16; bit; bit >>= 1)
    if ((root + bit) * (root + bit) <= square) root += bit;
  return (uint32_t)root;
}

// ---- the light sensor's events ------------------------------------------------------------------

static uint32_t minus_one(int32_t value) { return value > 0 ? (uint32_t)value - 1 : 0; }

bool br_als_feed(br_als_frame *f, uint16_t type, uint16_t code, int32_t value)
{
  if (type == EV_REL) {
    if (code == REL_RY) { f->clear = minus_one(value); f->have_clear = true; }
    else if (code == REL_X) f->ir = minus_one(value);
    else if (code == REL_RX) f->uv = minus_one(value);
  } else if (type == EV_ABS) {
    if (code == ABS_Y) f->clear_gain = minus_one(value);
    else if (code == ABS_Z) f->ir_gain = minus_one(value);
    else if (code == ABS_RX) f->uv_gain = minus_one(value);
  } else if (type == EV_SYN && code == SYN_REPORT) {
    bool whole = f->have_clear;
    f->have_clear = false;
    return whole;
  }
  return false;
}

uint32_t br_als_millilux(const br_als_frame *f, uint32_t millilux_per_count)
{
  uint64_t v = (uint64_t)f->clear * millilux_per_count;
  return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

bool br_als_changed(uint32_t last, uint32_t now, uint32_t ms_since)
{
  if (ms_since >= 2000) return true;
  if (ms_since < 200) return false;
  uint32_t delta = last > now ? last - now : now - last;
  uint32_t tenth = last / 10;
  return delta >= (tenth > 1000 ? tenth : 1000);
}

// ---- the session --------------------------------------------------------------------------------

struct br_bright {
  br_bright_info info;
  uint32_t als_scale;
  // panel
  int fd;                                 // the node (-1 when the level is published to a file instead)
  bool publish;                           // panel_dir: the level goes to <publish_dir>/brightness (brightness.h)
  char publish_dir[300];
  pthread_t panel_thread;
  pthread_mutex_t lock;
  pthread_cond_t wake;
  bool stop, pending, linear;
  uint32_t from, target, fade_ms;         // level scale
  uint32_t level;                         // where the fade is now
  uint64_t started_ms;
  uint32_t written;                       // the node's value written last
  uint32_t lit;                           // iOS's last level above 0 (br_bright_wake gives it back)
  bool lit_linear;
  // touch IC (Samsung's sec input class): its power state follows the display's
  char touch[TOUCH_MAX][200];             // each IC's `enabled` file
  bool touch_on;                          // the worker's, after open
  bool touch_sleep;                       // level 0 puts the IC to sleep
  unsigned touch_failures;
  // light sensor
  int als_fd;
  char als_enable[260];
  bool als_enabled_here;
  pthread_t als_thread;
  bool als_running;
  br_als_fn fn;
  void *fn_ctx;
};

static uint64_t now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static int read_u32(const char *path, uint32_t *out)
{
  char text[32];
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  if (n <= 0) return -1;
  text[n] = 0;
  char *end;
  unsigned long v = strtoul(text, &end, 10);
  if (end == text) return -1;
  *out = (uint32_t)v;
  return 0;
}

static int write_text(const char *path, const char *text)
{
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t n = write(fd, text, strlen(text));
  close(fd);
  return n < 0 ? -1 : 0;
}

void (*br_bright_trace)(const char *what, const char *value);

static void panel_write(br_bright *b, uint32_t value)
{
  char text[16];
  int n = snprintf(text, sizeof text, "%u\n", value);
  if (value == __atomic_load_n(&b->written, __ATOMIC_RELAXED)) return;
  if (br_bright_trace) { char plain[16]; snprintf(plain, sizeof plain, "%u", value); br_bright_trace("panel", plain); }
  if (b->publish) {                        // a file for the app (the overlay mode): whole, by a rename
    int rc = br_publish(b->publish_dir, "brightness", text);
    if (rc == 0) __atomic_store_n(&b->written, value, __ATOMIC_RELAXED);
    else { static unsigned failures; if (failures++ < 3) br_log(0, "brightness: %s/brightness: %s", b->publish_dir, strerror(-rc)); }
    return;
  }
  if (pwrite(b->fd, text, (size_t)n, 0) == n) __atomic_store_n(&b->written, value, __ATOMIC_RELAXED);
}

// How the touch ICs are told apart: the folder name's prefix, the input/name the IC reports, the file that wakes it.
typedef struct { const char *prefix, *ic, *node; } touch_rule;

// The touch ICs: every <dir>/<prefix>*/<node> whose input/name is the IC's name. Not the pen, not the touchpad, whatever
// their folders are called. The phone's own words come from the port (touch.*); without one, the engine's.
static unsigned touch_find(const char *dir, const touch_rule *rule, char nodes[TOUCH_MAX][200])
{
  DIR *d = opendir(dir);
  if (!d) return 0;
  struct dirent *e;
  unsigned n = 0;
  const size_t prefix = strlen(rule->prefix);
  while (n < TOUCH_MAX && (e = readdir(d))) {
    if (strncmp(e->d_name, rule->prefix, prefix)) continue;
    char path[256], name[48] = "";
    snprintf(path, sizeof path, "%.120s/%.40s/input/name", dir, e->d_name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t got = read(fd, name, sizeof name - 1);
    close(fd);
    if (got <= 0) continue;
    name[strcspn(name, "\r\n")] = 0;
    if (strcmp(name, rule->ic)) continue;
    snprintf(path, sizeof path, "%.120s/%.40s/%.40s", dir, e->d_name, rule->node);
    if (strlen(path) >= 200 || access(path, W_OK)) continue;
    memcpy(nodes[n++], path, strlen(path) + 1);
  }
  closedir(d);
  return n;
}

// What One UI's input HAL writes at a panel power change: "<display state>,<event>", state 2 on / 1 off, event 0
// early then 1 late. On: only after the backlight is not 0. A write that fails is logged (the first three) and
// nothing else changes.
static void touch_power(br_bright *b, bool on)
{
  for (unsigned i = 0; i < TOUCH_MAX && b->touch[i][0]; i++) {
    for (unsigned event = 0; event < 2; event++) {
      char text[8];
      snprintf(text, sizeof text, "%u,%u", on ? 2u : 1u, event);
      if (br_bright_trace) br_bright_trace("touch", text);
      snprintf(text, sizeof text, "%u,%u\n", on ? 2u : 1u, event);
      if (write_text(b->touch[i], text) && b->touch_failures++ < 3)
        br_log(0, "brightness: touch: %s <- %c,%u: %s", b->touch[i], on ? '2' : '1', event, strerror(errno));
    }
  }
  b->touch_on = on;
}

// Samsung's panel first ("panel"), then Qualcomm's name, then whatever is there.
static int panel_find(const char *dir, char *node, size_t size, uint32_t *max)
{
  static const char * const known[] = { "panel", "panel0-backlight" };
  char path[300];
  for (unsigned i = 0; i < 2; i++) {
    snprintf(path, sizeof path, "%s/%s/max_brightness", dir, known[i]);
    if (read_u32(path, max) == 0 && *max) { snprintf(node, size, "%.120s/%.60s/brightness", dir, known[i]); return 0; }
  }
  DIR *d = opendir(dir);
  if (!d) return -1;
  struct dirent *e;
  int found = -1;
  while (found && (e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    snprintf(path, sizeof path, "%s/%.100s/max_brightness", dir, e->d_name);
    if (read_u32(path, max) == 0 && *max) { snprintf(node, size, "%.120s/%.60s/brightness", dir, e->d_name); found = 0; }
  }
  closedir(d);
  return found;
}

static void *panel_worker(void *arg)
{
  br_bright *b = arg;
  pthread_mutex_lock(&b->lock);
  while (!b->stop) {
    if (!b->pending) { pthread_cond_wait(&b->wake, &b->lock); continue; }
    uint64_t elapsed = now_ms() - b->started_ms;
    b->level = br_bright_fade_at(b->from, b->target, elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed, b->fade_ms);
    if (b->level == b->target) b->pending = false;
    uint32_t value = br_bright_map(b->level, b->linear, b->info.floor, b->info.ceiling);
    bool more = b->pending, lit = b->target != 0, risen = b->level != 0;
    pthread_mutex_unlock(&b->lock);
    // iOS's level crosses 0 (it sleeps or wakes the display): the touch IC goes with it. Off: the IC first, then
    // the backlight. On: the backlight first (in a fade up, the first step above the lowest level).
    if (!lit && b->touch_on && b->touch_sleep) touch_power(b, false);
    panel_write(b, value);                 // outside the lock: br_bright_set never waits for the panel
    if (lit && risen && !b->touch_on) touch_power(b, true);
    if (more) usleep(STEP_MS * 1000u);
    pthread_mutex_lock(&b->lock);
  }
  pthread_mutex_unlock(&b->lock);
  return NULL;
}

#ifdef __linux__
static int als_find(const char *dir, const char *name, char *node, size_t size, char *event, size_t event_size)
{
  DIR *d = opendir(dir);
  if (!d) return -1;
  struct dirent *e;
  int fd = -1;
  while (fd < 0 && (e = readdir(d))) {
    if (strncmp(e->d_name, "event", 5)) continue;
    char path[190], got[80] = "";
    snprintf(path, sizeof path, "%.120s/%.60s", dir, e->d_name);
    int candidate = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);      // read only, and never grabbed
    if (candidate < 0) continue;
    if (ioctl(candidate, EVIOCGNAME(sizeof got), got) >= 0 && !strcmp(got, name)) {
      fd = candidate;
      snprintf(node, size, "%.190s", path);
      snprintf(event, event_size, "%.60s", e->d_name);
    } else close(candidate);
  }
  closedir(d);
  return fd;
}

static void als_enable(br_bright *b)
{
  if (b->als_enable[0] && write_text(b->als_enable, "1\n") == 0) b->als_enabled_here = true;
}

static void *als_worker(void *arg)
{
  br_bright *b = arg;
  br_als_frame frame = { 0 };
  uint32_t last_sent = 0;
  uint64_t sent_at = 0, heard_at = now_ms(), enabled_at = heard_at;
  bool sent = false;
  for (;;) {
    pthread_mutex_lock(&b->lock);
    bool stop = b->stop;
    br_als_fn fn = b->fn;
    void *ctx = b->fn_ctx;
    pthread_mutex_unlock(&b->lock);
    if (stop) break;
    struct pollfd p = { .fd = b->als_fd, .events = POLLIN };
    int ready = poll(&p, 1, 200);
    uint64_t now = now_ms();
    if (ready > 0 && (p.revents & POLLIN)) {
      struct input_event ev[32];
      ssize_t n = read(b->als_fd, ev, sizeof ev);
      for (ssize_t i = 0; n > 0 && i < n / (ssize_t)sizeof ev[0]; i++) {
        if (!br_als_feed(&frame, ev[i].type, ev[i].code, ev[i].value)) continue;
        heard_at = now;
        uint32_t millilux = br_als_millilux(&frame, b->als_scale);
        if (fn && (!sent || br_als_changed(last_sent, millilux, (uint32_t)(now - sent_at)))) {
          br_als_sample sample = { millilux, frame.clear, frame.ir, frame.uv };
          fn(ctx, &sample);
          last_sent = millilux; sent_at = now; sent = true;
        }
      }
    } else if (ready > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      br_log(0, "brightness: the light sensor's device went away");
      break;
    }
    // The camera HAL turns the same sensor on and off (its flicker detection): turn it on again.
    if (now - heard_at > ALS_STALE_MS && now - enabled_at > ALS_STALE_MS) { als_enable(b); enabled_at = now; }
  }
  return NULL;
}

static void als_open(br_bright *b, const br_bright_options *o)
{
  char event[64] = "";
  const char *dir = o->input_dir ? o->input_dir : "/dev/input", *name = o->als_name ? o->als_name : br_port_text_or("sensors.als_name", BR_SHAPE_INPUT_NAME, "als_rear");
  if (!*name) { br_log(1, "brightness: no light sensor on this phone (the port's sensors.als_name is empty): auto-brightness has no input"); return; }
  b->als_fd = als_find(dir, name, b->info.als_node, sizeof b->info.als_node, event, sizeof event);
  if (b->als_fd < 0) { br_log(1, "brightness: no light sensor: no input device named %s under %s (auto-brightness has no input)", name, dir); return; }
  uint32_t enabled = 0;
  char path[260];
  snprintf(path, sizeof path, "%s/%s/device/enable", o->input_sysfs ? o->input_sysfs : "/sys/class/input", event);
  if (access(path, W_OK) == 0) {
    snprintf(b->als_enable, sizeof b->als_enable, "%s", path);
    if (read_u32(path, &enabled) || !enabled) als_enable(b);
  }
  if (pthread_create(&b->als_thread, NULL, als_worker, b)) { close(b->als_fd); b->als_fd = -1; return; }
  b->als_running = true;
  b->info.als = true;
  br_log(1, "brightness: light sensor on: %s (%s, not grabbed), %u millilux per clear count%s", b->info.als_node, name, b->als_scale,
         b->als_enabled_here ? ", turned on here" : b->als_enable[0] ? ", was on" : ", no enable file");
}
#else
static void als_open(br_bright *b, const br_bright_options *o) { (void)b; (void)o; }
#endif

static uint32_t env_u32(const char *name, uint32_t fallback)
{
  const char *text = getenv(name);
  return text && *text ? (uint32_t)strtoul(text, NULL, 10) : fallback;
}

br_bright *br_bright_open(const br_bright_options *options)
{
  br_bright_options o = { 0 };
  if (options) o = *options;
  else {
    o.ceiling = env_u32("ONEIOS_BRIGHT_MAX", 0);
    o.floor = env_u32("ONEIOS_BRIGHT_MIN", 0);
    o.max_nits = env_u32("ONEIOS_BRIGHT_NITS", 0);
    o.als_millilux_per_count = env_u32("ONEIOS_ALS_SCALE", 0);
    o.start_percent = env_u32("ONEIOS_BRIGHT_START", 0);
    if (getenv("ONEIOS_TSP_DIR") && *getenv("ONEIOS_TSP_DIR")) o.touch_dir = getenv("ONEIOS_TSP_DIR");
    o.no_touch_off = env_u32("ONEIOS_TSP_OFF", 1) == 0;
  }
  br_bright *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  b->fd = b->als_fd = -1;
  b->als_scale = o.als_millilux_per_count ? o.als_millilux_per_count : (uint32_t)br_port_int_or("sensors.als_scale", 1, 1000000, 1000);
  b->info.max_nits = o.max_nits ? o.max_nits : 500;
  b->info.als_scale = b->als_scale;
  pthread_mutex_init(&b->lock, NULL);
  pthread_cond_init(&b->wake, NULL);

  const char *dir = o.backlight_dir ? o.backlight_dir : "/sys/class/backlight";
  bool found = false;
  if (o.panel_dir) {
    // The overlay mode: no backlight node, a file for the app (brightness.h). The scale is the bridge channel's own.
    if (access(o.panel_dir, W_OK | X_OK) == 0 &&                                // a folder that is not there is no panel (errno stays for the log)
        snprintf(b->publish_dir, sizeof b->publish_dir, "%s", o.panel_dir) < (int)sizeof b->publish_dir &&
        snprintf(b->info.node, sizeof b->info.node, "%.150s/brightness", o.panel_dir) < (int)sizeof b->info.node) {
      b->publish = true;
      b->info.max_brightness = BR_BRIGHT_FULL;
      if (read_u32(b->info.node, &b->info.saved)) b->info.saved = 0;           // no seed from the app
      if (b->info.saved > BR_BRIGHT_FULL) b->info.saved = BR_BRIGHT_FULL;
      found = true;
    }
  } else found = panel_find(dir, b->info.node, sizeof b->info.node, &b->info.max_brightness) == 0 &&
                 read_u32(b->info.node, &b->info.saved) == 0 && (b->fd = open(b->info.node, O_WRONLY | O_CLOEXEC)) >= 0;
  if (found) {
    b->info.ceiling = b->publish ? BR_BRIGHT_FULL
                      : o.ceiling && o.ceiling <= b->info.max_brightness ? o.ceiling : ceiling_for(b->info.max_brightness);
    b->info.floor = o.floor ? o.floor : 1;
    if (b->info.floor > b->info.ceiling) b->info.floor = b->info.ceiling;
    b->written = b->info.saved;
    b->info.start = b->info.saved;
    if (b->info.saved == 0) {
      // One UI left the panel off (the switch blanks it). iOS takes the level it finds as its own, so 0 would be a
      // session at the dimmest setting: start from the middle of the slider, and light the panel now.
      uint32_t percent = o.start_percent && o.start_percent <= 100 ? o.start_percent : 50;
      b->info.start = br_bright_map(BR_BRIGHT_FULL * percent / 100, false, b->info.floor, b->info.ceiling);
      panel_write(b, b->info.start);
    }
    b->level = b->target = level_of(b->info.start, b->info.floor, b->info.ceiling);
    b->lit = b->target;
    if (pthread_create(&b->panel_thread, NULL, panel_worker, b) == 0) b->info.panel = true;
    else { close(b->fd); b->fd = -1; }
  }
  int panel_errno = errno;
  // The touch IC, before the worker can run: One UI may have left it off, and nothing in a session wakes it.
  const char *touch_dir = o.touch_dir ? o.touch_dir : br_port_text_or("touch.wake_dir", BR_SHAPE_CLASS_DIR, "/sys/class/sec");
  const touch_rule rule = { br_port_text_or("touch.wake_prefix", BR_SHAPE_PREFIX16, "tsp"), br_port_text_or("touch.ic_name", BR_SHAPE_INPUT_NAME, "sec_touchscreen"),
                            br_port_text_or("touch.wake_node", BR_SHAPE_SNAKE32, "enabled") };
  const bool no_ic = !*touch_dir || !*rule.prefix || !*rule.ic || !*rule.node;       // a port key that is empty: no such touch IC
  b->info.touch_nodes = o.no_touch || no_ic ? 0 : touch_find(touch_dir, &rule, b->touch);
  b->touch_sleep = !o.no_touch_off;
  if (o.no_touch) br_log(1, "brightness: touch: the touch ICs are not looked for (no root): their power state is left alone");
  else if (no_ic) br_log(1, "brightness: touch: the port names no touch IC to wake: its power state is left alone");
  else if (b->info.touch_nodes) {
    touch_power(b, true);
    br_log(1, "brightness: touch: %u IC%s under %s (%s) woken; %s", b->info.touch_nodes, b->info.touch_nodes > 1 ? "s" : "", touch_dir, b->touch[0],
           b->touch_sleep ? "asleep while iOS's level is 0, woken when it is not" : "kept awake at level 0 (ONEIOS_TSP_OFF=0)");
  } else br_log(1, "brightness: touch: no %s IC under %s: its power state is left alone", rule.ic, touch_dir);
  if (b->info.panel && b->publish)
    br_log(1, "brightness: panel on: published to %s for the app, %u..%u of %u (the app's seed %u%s), the slider squared", b->info.node,
           b->info.floor, b->info.ceiling, b->info.max_brightness, b->info.saved, b->info.saved ? "" : ": iOS starts from the start level");
  else if (b->info.panel)
    br_log(1, "brightness: panel on: %s, %u..%u of %u (One UI left %u%s), the slider squared", b->info.node, b->info.floor, b->info.ceiling,
           b->info.max_brightness, b->info.saved, b->info.saved ? "" : ": iOS starts from the start level");
  else br_log(0, "brightness: panel off: no writable backlight device under %s: %s", o.panel_dir ? o.panel_dir : dir, strerror(panel_errno));

  if (!o.no_als) als_open(b, &o);
  if (!b->info.panel && !b->info.als) { br_bright_close(b); return NULL; }
  return b;
}

void br_bright_info_get(const br_bright *b, br_bright_info *out) { *out = b->info; }

void br_bright_set(br_bright *b, uint32_t level, bool linear, uint32_t fade_ms)
{
  if (!b || !b->info.panel) return;
  if (level > BR_BRIGHT_FULL) level = BR_BRIGHT_FULL;
  if (fade_ms > 10000) fade_ms = 10000;
  pthread_mutex_lock(&b->lock);
  b->from = b->level;
  b->target = level;
  b->linear = linear;
  if (level) { b->lit = level; b->lit_linear = linear; }
  b->fade_ms = fade_ms;
  b->started_ms = now_ms();
  b->pending = true;
  pthread_cond_signal(&b->wake);
  pthread_mutex_unlock(&b->lock);
}

// The side key while iOS keeps the panel dark (level 0): iOS's last lit level again, as a phone's panel driver gives
// the backlight back when the display powers on. iOS 27 darkens the display with brightness-nits 0 but gives the level
// back on a wake only as DisplayBrightness, a float that reaches the kernel as the integer 0
// (drivers/brightness/README.md, "DisplayBrightness"), so after a lock the panel stayed dark and the touch IC asleep
// (the Galaxy S25 Ultra, 2026-11-13). A press while the panel is lit changes nothing: iOS sends the 0 itself.
bool br_bright_dark(br_bright *b)
{
  if (!b || !b->info.panel) return false;
  pthread_mutex_lock(&b->lock);
  bool dark = b->target == 0;
  pthread_mutex_unlock(&b->lock);
  return dark;
}

bool br_bright_wake(br_bright *b)
{
  if (!b || !b->info.panel) return false;
  bool woke = false;
  pthread_mutex_lock(&b->lock);
  if (b->target == 0 && b->lit) {
    b->from = b->level;
    b->target = b->lit;
    b->linear = b->lit_linear;
    b->fade_ms = 0;
    b->started_ms = now_ms();
    b->pending = true;
    woke = true;
    pthread_cond_signal(&b->wake);
  }
  pthread_mutex_unlock(&b->lock);
  return woke;
}

uint32_t br_bright_current(br_bright *b) { return __atomic_load_n(&b->written, __ATOMIC_RELAXED); }

uint32_t br_bright_level(br_bright *b) { return level_of(br_bright_current(b), b->info.floor, b->info.ceiling); }

void br_bright_listen(br_bright *b, br_als_fn fn, void *ctx)
{
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  b->fn = fn;
  b->fn_ctx = ctx;
  pthread_mutex_unlock(&b->lock);
}

void br_bright_close(br_bright *b)
{
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  b->stop = true;
  pthread_cond_signal(&b->wake);
  pthread_mutex_unlock(&b->lock);
  if (b->info.panel) {
    pthread_join(b->panel_thread, NULL);
    // One UI's own value; system_server sets it again when it starts. If that was 0, the start value: the return's
    // screen needs a lit panel. Always written: the node may have been set outside the bridge during the session
    // (`oneios-tool phone backlight set N`, or by hand), so the bridge's own last write is not the node's value.
    __atomic_store_n(&b->written, UINT32_MAX, __ATOMIC_RELAXED);
    panel_write(b, b->info.start);
  }
  if (b->info.touch_nodes) touch_power(b, true);     // after the backlight; the return finds the IC awake
  if (b->als_running) pthread_join(b->als_thread, NULL);
  if (b->als_enabled_here) (void)write_text(b->als_enable, "0\n");
  if (b->als_fd >= 0) close(b->als_fd);
  if (b->fd >= 0) close(b->fd);
  pthread_mutex_destroy(&b->lock);
  pthread_cond_destroy(&b->wake);
  free(b);
}
