// SPDX-License-Identifier: MIT
// Host unit tests of the brightness bridge: the curve, the fade, the light sensor's events and its
// conversion, and the session on a fake backlight device (a folder). No phone.
#define _GNU_SOURCE
#include "brightness.h"
#include "bridges/bridges.h"
#include "bridges/port.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// The kernel's codes, written out so the test does not depend on the host's headers.
enum { T_SYN = 0, T_REL = 2, T_ABS = 3, C_REL_X = 0, C_REL_RX = 3, C_REL_RY = 4, C_REL_RZ = 5, C_ABS_Y = 1, C_ABS_Z = 2, C_ABS_RX = 3 };

static void test_curve(void)
{
  // Samsung's doubled ranges end the slider at the manual maximum; any other range is used whole.
  CHECK(br_bright_ceiling(510) == 255 && br_bright_ceiling(51000) == 25500 && br_bright_ceiling(12750) == 6375);
  CHECK(br_bright_ceiling(255) == 255 && br_bright_ceiling(25500) == 25500 && br_bright_ceiling(4095) == 4095);

  // The ends: 0 is the floor (never 0), full is the ceiling.
  CHECK(br_bright_map(0, false, 1, 255) == 1 && br_bright_map(BR_BRIGHT_FULL, false, 1, 255) == 255);
  CHECK(br_bright_map(0, true, 1, 25500) == 1 && br_bright_map(BR_BRIGHT_FULL, true, 1, 25500) == 25500);
  CHECK(br_bright_map(BR_BRIGHT_FULL + 99, false, 1, 255) == 255);          // clamped
  // Half the slider is a quarter of the light; half of a linear level is half.
  CHECK(br_bright_map(BR_BRIGHT_FULL / 2, false, 0, 25500) == 6375);
  CHECK(br_bright_map(BR_BRIGHT_FULL / 2, true, 0, 25500) == 12750);
  CHECK(br_bright_map(BR_BRIGHT_FULL / 2, false, 1, 255) == 64 || br_bright_map(BR_BRIGHT_FULL / 2, false, 1, 255) == 65);
  // Never falling, and inside the range, over the whole scale and for both ranges.
  for (unsigned linear = 0; linear < 2; linear++) {
    uint32_t last = 0;
    bool ok = true;
    for (uint32_t level = 0; level <= BR_BRIGHT_FULL; level += 5) {
      uint32_t v = br_bright_map(level, linear, 1, 25500);
      if (v < last || v < 1 || v > 25500) ok = false;
      last = v;
    }
    CHECK(ok);
  }
  // A range with nothing in it does not divide by zero.
  CHECK(br_bright_map(1000, false, 7, 7) == 7 && br_bright_map(1000, true, 9, 7) == 7);

  // The fade: a line from one level to the other, both ways, and no fade is a jump.
  CHECK(br_bright_fade_at(0, 60000, 0, 300) == 0 && br_bright_fade_at(0, 60000, 150, 300) == 30000 && br_bright_fade_at(0, 60000, 300, 300) == 60000);
  CHECK(br_bright_fade_at(60000, 0, 100, 300) == 40000 && br_bright_fade_at(60000, 0, 999, 300) == 0);
  CHECK(br_bright_fade_at(123, 456, 0, 0) == 456);
}

static void test_als(void)
{
  br_als_frame f = { 0 };
  // One report as stk_sec_report sends it: infrared, UV, clear (each + 1), the gains, the sync.
  CHECK(!br_als_feed(&f, T_REL, C_REL_X, 41));
  CHECK(!br_als_feed(&f, T_REL, C_REL_RX, 11));
  CHECK(!br_als_feed(&f, T_REL, C_REL_RY, 351));
  CHECK(!br_als_feed(&f, T_ABS, C_ABS_Y, 17));
  CHECK(!br_als_feed(&f, T_ABS, C_ABS_Z, 17));
  CHECK(br_als_feed(&f, T_SYN, 0, 0));
  CHECK(f.clear == 350 && f.ir == 40 && f.uv == 10 && f.clear_gain == 16 && f.ir_gain == 16);
  CHECK(br_als_millilux(&f, 1000) == 350000 && br_als_millilux(&f, 250) == 87500);
  // A sync without a clear value (the flush event, or the flicker frequency alone) is not a reading.
  CHECK(!br_als_feed(&f, T_SYN, 0, 0));
  CHECK(!br_als_feed(&f, T_REL, C_REL_RZ, 100) && !br_als_feed(&f, T_SYN, 0, 0));
  // Darkness is sent as 1 (the driver adds 1 so the event is not dropped): 0 counts, 0 lux.
  CHECK(!br_als_feed(&f, T_REL, C_REL_RY, 1) && br_als_feed(&f, T_SYN, 0, 0) && f.clear == 0 && br_als_millilux(&f, 1000) == 0);
  // A value that could not come from the driver does not go negative; a huge one saturates.
  CHECK(!br_als_feed(&f, T_REL, C_REL_RY, -5) && br_als_feed(&f, T_SYN, 0, 0) && f.clear == 0);
  f.clear = 0xffffffffu;
  CHECK(br_als_millilux(&f, 1000) == 0xffffffffu);

  // What is sent on: not faster than 5 a second, a tenth of change (1 lux in the dark), a repeat at 2 s.
  CHECK(!br_als_changed(100000, 500000, 50));
  CHECK(br_als_changed(100000, 111000, 250) && !br_als_changed(100000, 109000, 250) && br_als_changed(100000, 89000, 250));
  CHECK(br_als_changed(0, 1000, 250) && !br_als_changed(0, 900, 250) && !br_als_changed(2000, 2500, 250));
  CHECK(br_als_changed(100000, 100000, 2000));
}

static void put(const char *dir, const char *name, const char *text)
{
  char path[400];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "w");
  if (f) { fputs(text, f); fclose(f); }
}

static unsigned get(const char *dir, const char *name)
{
  char path[400];
  unsigned v = 0xffffffffu;
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "r");
  if (f) { if (fscanf(f, "%u", &v) != 1) v = 0xffffffffu; fclose(f); }
  return v;
}

// ---- the touch IC follows the display ------------------------------------------------------------
static char trace[4096];
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static void on_trace(const char *what, const char *value)
{
  pthread_mutex_lock(&trace_lock);
  size_t used = strlen(trace);
  snprintf(trace + used, sizeof trace - used, "%s%c:%s", used ? " " : "", what[0], value);
  pthread_mutex_unlock(&trace_lock);
}
static bool trace_is(const char *want)
{
  pthread_mutex_lock(&trace_lock);
  bool same = !strcmp(trace, want);
  if (!same) printf("  trace: %s\n  want:  %s\n", trace, want);
  trace[0] = 0;
  pthread_mutex_unlock(&trace_lock);
  return same;
}

static void touch_node(const char *sec, const char *folder, const char *name, bool enabled_is_folder)
{
  char path[400];
  snprintf(path, sizeof path, "%s/%s", sec, folder); mkdir(path, 0755);
  snprintf(path, sizeof path, "%s/%s/input", sec, folder); mkdir(path, 0755);
  put(path, "name", name);
  snprintf(path, sizeof path, "%s/%s", sec, folder);
  if (enabled_is_folder) { strcat(path, "/enabled"); mkdir(path, 0755); }
  else put(path, "enabled", "0,0\n");
}

static void test_touch(void)
{
  char tmp[] = "/tmp/oneios-touch-XXXXXX", panel[300], sec[300], tsp[340], nosec[300];
  CHECK(mkdtemp(tmp) != NULL);
  snprintf(panel, sizeof panel, "%s/panel", tmp);
  snprintf(sec, sizeof sec, "%s/sec", tmp);
  snprintf(tsp, sizeof tsp, "%s/tsp", sec);
  snprintf(nosec, sizeof nosec, "%s/nosec", tmp);
  mkdir(panel, 0755); mkdir(sec, 0755); mkdir(nosec, 0755);
  put(panel, "max_brightness", "255\n"); put(panel, "brightness", "100\n");
  touch_node(sec, "tsp", "sec_touchscreen\n", false);
  touch_node(sec, "tsp_pen", "sec_e-pen\n", false);              // a tsp* folder that is not the touchscreen
  touch_node(sec, "sec_epen", "sec_touchscreen\n", false);       // the right name under a folder that is not tsp*
  touch_node(sec, "tsp_pad", "sec_touchpad\n", false);
  br_bright_trace = on_trace;

  br_bright_options o = { .backlight_dir = tmp, .touch_dir = sec, .no_als = true };
  br_bright *b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    // The start: the one touchscreen is woken, the panel (lit by One UI) is not written.
    CHECK(i.touch_nodes == 1 && i.start == 100 && trace_is("t:2,0 t:2,1"));
    CHECK(get(tsp, "enabled") == 2);
    // A level change with the display on touches the panel only.
    br_bright_set(b, BR_BRIGHT_FULL, false, 0); usleep(80000);
    CHECK(trace_is("p:255"));
    // iOS sleeps the display: the IC first (1,0 then 1,1), then the backlight; and only once.
    br_bright_set(b, 0, false, 0); usleep(80000);
    CHECK(trace_is("t:1,0 t:1,1 p:1") && get(tsp, "enabled") == 1);
    br_bright_set(b, 0, false, 0); usleep(80000);
    CHECK(trace_is(""));
    // iOS wakes it: the backlight first, then 2,0 and 2,1.
    br_bright_set(b, BR_BRIGHT_FULL, false, 0); usleep(80000);
    CHECK(trace_is("p:255 t:2,0 t:2,1") && get(tsp, "enabled") == 2);
    // The pen's and the touchpad's nodes were never written.
    CHECK(get(sec, "tsp_pen/enabled") == 0 && get(sec, "sec_epen/enabled") == 0 && get(sec, "tsp_pad/enabled") == 0);
    // Closed while the display sleeps: One UI's level, then the IC awake again.
    br_bright_set(b, 0, false, 0); usleep(80000);
    CHECK(trace_is("t:1,0 t:1,1 p:1"));
    br_bright_close(b);
    CHECK(trace_is("p:100 t:2,0 t:2,1") && get(tsp, "enabled") == 2);
  }
  // A fade to 0: the IC sleeps at the start of the fade; a fade up from 0: awake after the first step.
  b = br_bright_open(&o);
  if (b) {
    trace_is("t:2,0 t:2,1");
    br_bright_set(b, 0, false, 100); usleep(200000);
    pthread_mutex_lock(&trace_lock);
    CHECK(!strncmp(trace, "t:1,0 t:1,1 p:", 14) && strstr(trace, " p:1") && !strstr(trace, "t:2"));
    trace[0] = 0;
    pthread_mutex_unlock(&trace_lock);
    br_bright_set(b, BR_BRIGHT_FULL, false, 100); usleep(200000);
    pthread_mutex_lock(&trace_lock);
    CHECK(!strncmp(trace, "p:", 2) && strstr(trace, " t:2,0 t:2,1 p:") && !strstr(trace, "t:1"));
    trace[0] = 0;
    pthread_mutex_unlock(&trace_lock);
    br_bright_close(b);
    trace_is("p:100 t:2,0 t:2,1");
  }
  // The side key while iOS keeps the panel dark (br_bright_wake): iOS's last lit level again, the IC awake after the
  // backlight; a press while the panel is lit changes nothing (iOS darkens it itself).
  b = br_bright_open(&o);
  if (b) {
    char want[64];
    uint32_t half = br_bright_map(BR_BRIGHT_FULL / 2, true, 1, 255);
    trace_is("t:2,0 t:2,1");
    CHECK(!br_bright_wake(b));
    usleep(80000);
    CHECK(trace_is(""));
    br_bright_set(b, BR_BRIGHT_FULL / 2, true, 0); usleep(80000);
    snprintf(want, sizeof want, "p:%u", half);
    CHECK(trace_is(want));
    br_bright_set(b, 0, false, 0); usleep(80000);
    CHECK(trace_is("t:1,0 t:1,1 p:1") && get(tsp, "enabled") == 1);
    CHECK(br_bright_wake(b));
    usleep(80000);
    snprintf(want, sizeof want, "p:%u t:2,0 t:2,1", half);
    CHECK(trace_is(want) && get(tsp, "enabled") == 2);
    CHECK(!br_bright_wake(b));
    usleep(80000);
    CHECK(trace_is(""));
    br_bright_close(b);
    trace_is("p:100 t:2,0 t:2,1");
  }
  // ONEIOS_TSP_OFF=0: level 0 leaves the IC awake.
  o.no_touch_off = true;
  b = br_bright_open(&o);
  if (b) {
    trace_is("t:2,0 t:2,1");
    br_bright_set(b, 0, false, 0); usleep(80000);
    CHECK(trace_is("p:1"));
    br_bright_close(b);
    trace_is("p:100 t:2,0 t:2,1");
  }
  o.no_touch_off = false;
  // The node set outside the bridge during the session (`oneios-tool phone backlight set N`): the close writes One UI's
  // value back even when the bridge's own last write was that same value.
  b = br_bright_open(&o);
  if (b) {
    usleep(80000);
    (void)trace_is("");
    put(panel, "brightness", "5350\n");
    br_bright_close(b);
    CHECK(get(panel, "brightness") == 100);
    (void)trace_is("");
  }
  // One UI left the panel at 0: iOS starts from the middle of the slider (a quarter of the light), the panel is
  // lit before the IC is woken, and the close leaves it lit.
  put(panel, "brightness", "0\n");
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    CHECK(i.saved == 0 && i.start == 64 && get(panel, "brightness") == 64 && trace_is("p:64 t:2,0 t:2,1"));
    CHECK(br_bright_level(b) > 32000 && br_bright_level(b) < 33500);
    br_bright_set(b, 0, false, 0); usleep(80000);
    trace_is("t:1,0 t:1,1 p:1");
    br_bright_close(b);
    CHECK(trace_is("p:64 t:2,0 t:2,1") && get(panel, "brightness") == 64);
  }
  o.start_percent = 100;
  put(panel, "brightness", "0\n");
  b = br_bright_open(&o);
  if (b) { CHECK(get(panel, "brightness") == 255); br_bright_close(b); }
  o.start_percent = 0;
  put(panel, "brightness", "100\n");
  trace_is(trace);
  // A phone without the node: no touch writes, the panel works.
  o.touch_dir = nosec;
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    CHECK(i.touch_nodes == 0);
    br_bright_set(b, 0, false, 0); usleep(80000);
    br_bright_set(b, BR_BRIGHT_FULL, false, 0); usleep(80000);
    br_bright_close(b);
    CHECK(trace_is("p:1 p:255 p:100"));
  }
  // A write that fails (the file cannot be opened for writing): tried, logged, and the panel still follows.
  touch_node(nosec, "tsp", "sec_touchscreen\n", true);
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    CHECK(i.touch_nodes == 1 && trace_is("t:2,0 t:2,1"));
    br_bright_set(b, 0, false, 0); usleep(80000);
    br_bright_set(b, BR_BRIGHT_FULL, false, 0); usleep(80000);
    CHECK(trace_is("t:1,0 t:1,1 p:1 p:255 t:2,0 t:2,1") && get(panel, "brightness") == 255);
    br_bright_close(b);
  }
  br_bright_trace = NULL;
  char command[400];
  snprintf(command, sizeof command, "rm -rf %s", tmp);
  CHECK(system(command) == 0);
}

static void test_session(void)
{
  char tmp[] = "/tmp/oneios-bright-XXXXXX", panel[300], other[300], empty[300];
  CHECK(mkdtemp(tmp) != NULL);
  snprintf(other, sizeof other, "%s/aaa-led", tmp);
  snprintf(panel, sizeof panel, "%s/panel", tmp);
  snprintf(empty, sizeof empty, "%s/none", tmp);
  mkdir(other, 0755); mkdir(panel, 0755); mkdir(empty, 0755);
  put(other, "max_brightness", "100\n"); put(other, "brightness", "50\n");
  put(panel, "max_brightness", "51000\n"); put(panel, "brightness", "9000\n");

  br_bright_options o = { .backlight_dir = tmp, .no_als = true };
  br_bright *b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    // Samsung's "panel" wins over another device, the slider ends at the manual maximum.
    CHECK(i.panel && !i.als && strstr(i.node, "/panel/brightness") && i.max_brightness == 51000 && i.ceiling == 25500 && i.floor == 1 && i.saved == 9000);
    CHECK(br_bright_current(b) == 9000);
    // Where One UI left the panel, on the slider's scale: the map of that level is the value again (to a step).
    uint32_t at = br_bright_map(br_bright_level(b), false, i.floor, i.ceiling);
    CHECK(at >= 8999 && at <= 9001);
    br_bright_set(b, BR_BRIGHT_FULL, false, 0);
    usleep(100000);
    CHECK(get(panel, "brightness") == 25500 && br_bright_current(b) == 25500 && br_bright_level(b) == BR_BRIGHT_FULL);
    br_bright_set(b, 0, false, 0);                                  // iOS's display off: the floor, not 0
    usleep(100000);
    CHECK(get(panel, "brightness") == 1);
    br_bright_set(b, BR_BRIGHT_FULL / 2, true, 0);
    usleep(100000);
    CHECK(get(panel, "brightness") == 12750);
    // A fade passes through values between the two and ends on the target.
    br_bright_set(b, BR_BRIGHT_FULL, true, 200);
    usleep(100000);
    unsigned mid = get(panel, "brightness");
    CHECK(mid > 12750 && mid < 25500);
    usleep(250000);
    CHECK(get(panel, "brightness") == 25500);
    // A fade cut short by the close still leaves One UI's value.
    br_bright_set(b, 0, false, 5000);
    usleep(50000);
    br_bright_close(b);
    CHECK(get(panel, "brightness") == 9000);
    CHECK(get(other, "brightness") == 50);                          // the other device was never touched
  }
  // The ceiling and the floor can be set; a ceiling past the device's range is not taken.
  o.ceiling = 30000; o.floor = 300;
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) {
    br_bright_info i;
    br_bright_info_get(b, &i);
    CHECK(i.ceiling == 30000 && i.floor == 300);
    br_bright_close(b);
  }
  o.ceiling = 99999; o.floor = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info i; br_bright_info_get(b, &i); CHECK(i.ceiling == 25500); br_bright_close(b); }
  // No device at all: no bridge.
  o.backlight_dir = empty; o.ceiling = 0;
  CHECK(br_bright_open(&o) == NULL);

  char command[400];
  snprintf(command, sizeof command, "rm -rf %s", tmp);
  CHECK(system(command) == 0);
}


// ---- the port file's keys -----------------------------------------------------------------------
static char said[2048];
static void on_said(int level, const char *line) { (void)level; size_t n = strlen(said); snprintf(said + n, sizeof said - n, "%s\n", line); }

static void port_text(const char *text)
{
  char why[160];
  if (br_port_load_text(text, strlen(text), why, sizeof why)) { printf("port text refused: %s\n", why); exit(1); }
}

static void load_golden(void)
{
  static const char *const where[] = { "../tests/golden-s25.port.conf", "tests/golden-s25.port.conf", "../bridges/tests/golden-s25.port.conf" };
  char why[160];
  for (unsigned i = 0; i < 3; i++) if (access(where[i], R_OK) == 0) { if (br_port_load(where[i], why, sizeof why)) { printf("golden: %s\n", why); exit(1); } return; }
  printf("no golden port file\n");
  exit(1);
}

// A backlight device with this maximum, in a folder of its own; opened without a light sensor.
static uint32_t ceiling_of(const char *tmp, uint32_t max, uint32_t ceiling)
{
  char panel[300], text[32];
  snprintf(panel, sizeof panel, "%s/panel", tmp);
  mkdir(panel, 0755);
  snprintf(text, sizeof text, "%u\n", max);
  put(panel, "max_brightness", text);
  put(panel, "brightness", "10\n");
  br_bright_options o = { .backlight_dir = tmp, .no_als = true, .no_touch = true, .ceiling = ceiling };
  br_bright *b = br_bright_open(&o);
  uint32_t got = 0;
  if (b) { br_bright_info i; br_bright_info_get(b, &i); got = i.ceiling; br_bright_close(b); }
  return got;
}

static void test_port_ceiling(void)
{
  char tmp[] = "/tmp/asoft-bport-XXXXXX";
  CHECK(mkdtemp(tmp) != NULL);
  br_port_clear();
  // the engine's own list: no port, and a port that leaves the key out
  static const uint32_t maxima[] = { 255, 510, 4095, 12750, 25500, 51000, 800, 1020 };
  for (unsigned i = 0; i < sizeof maxima / sizeof *maxima; i++) CHECK(ceiling_of(tmp, maxima[i], 0) == br_bright_ceiling(maxima[i]));
  CHECK(ceiling_of(tmp, 510, 0) == 255 && ceiling_of(tmp, 800, 0) == 800);
  port_text("port.id=x/y\n");
  CHECK(ceiling_of(tmp, 510, 0) == 255 && ceiling_of(tmp, 51000, 0) == 25500 && ceiling_of(tmp, 12750, 0) == 6375 && ceiling_of(tmp, 800, 0) == 800);
  // the golden file's list is the one the code had: 510, 51000, 12750 are halved, nothing else
  load_golden();
  for (unsigned i = 0; i < sizeof maxima / sizeof *maxima; i++) CHECK(ceiling_of(tmp, maxima[i], 0) == br_bright_ceiling(maxima[i]));
  CHECK(ceiling_of(tmp, 510, 0) == 255 && ceiling_of(tmp, 51000, 0) == 25500 && ceiling_of(tmp, 12750, 0) == 6375 && ceiling_of(tmp, 25500, 0) == 25500);
  long list[8];
  unsigned n = 0;
  CHECK(br_port_ints("brightness.halve_at", 2, 1000000, 0, 4, list, &n) == BR_PORT_SET && n == 3 && list[0] == 510 && list[1] == 51000 && list[2] == 12750);
  CHECK(br_bright_ceiling_by(510, list, n) == 255 && br_bright_ceiling_by(4095, list, n) == 4095 && br_bright_ceiling_by(510, list, 0) == 510);
  // another list, an empty one (never halved), and a bad one
  port_text("brightness.halve_at=800,1020\n");
  CHECK(ceiling_of(tmp, 800, 0) == 400 && ceiling_of(tmp, 1020, 0) == 510 && ceiling_of(tmp, 510, 0) == 510 && ceiling_of(tmp, 51000, 0) == 51000);
  port_text("brightness.halve_at=\n");
  CHECK(ceiling_of(tmp, 510, 0) == 510 && ceiling_of(tmp, 12750, 0) == 12750 && ceiling_of(tmp, 800, 0) == 800);
  br_log_sink = on_said;
  port_text("brightness.halve_at=1,2,3\n");                              // 1 is below the range
  said[0] = 0;
  CHECK(ceiling_of(tmp, 510, 0) == 255 && strstr(said, "brightness.halve_at"));      // the engine's list
  port_text("brightness.halve_at=1,2,3,4,5\n");
  CHECK(ceiling_of(tmp, 510, 0) == 255);
  br_log_sink = NULL;
  // ONEIOS_BRIGHT_MAX (options.ceiling) wins over the list
  port_text("brightness.halve_at=800\n");
  CHECK(ceiling_of(tmp, 800, 300) == 300 && ceiling_of(tmp, 800, 0) == 400);
  br_port_clear();
  char command[400];
  snprintf(command, sizeof command, "rm -rf %s", tmp);
  CHECK(system(command) == 0);
}

static void test_port_touch(void)
{
  char tmp[] = "/tmp/asoft-tport-XXXXXX", panel[300], sec[300], mine[300];
  CHECK(mkdtemp(tmp) != NULL);
  snprintf(panel, sizeof panel, "%s/panel", tmp);
  snprintf(sec, sizeof sec, "%s/sec", tmp);
  snprintf(mine, sizeof mine, "%s/mine", tmp);
  mkdir(panel, 0755); mkdir(sec, 0755); mkdir(mine, 0755);
  put(panel, "max_brightness", "255\n"); put(panel, "brightness", "100\n");
  touch_node(sec, "tsp", "sec_touchscreen\n", false);
  touch_node(mine, "tp0", "my_touch\n", false);
  put(mine, "tp0/wake", "0,0\n");
  br_bright_trace = on_trace;
  trace_is(trace);
  br_bright_options o = { .backlight_dir = tmp, .no_als = true, .touch_dir = sec };
  br_bright_info i;
  br_bright *b;
  br_log_sink = on_said;
  said[0] = 0;
  // no port: the code's own names; and the same with the golden file and with a port that does not mention touch
  br_port_clear();
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && get(sec, "tsp/enabled") == 2 && trace_is("t:2,0 t:2,1")); br_bright_close(b); trace_is(trace); }
  put(sec, "tsp/enabled", "0,0\n");
  load_golden();
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && get(sec, "tsp/enabled") == 2 && trace_is("t:2,0 t:2,1")); br_bright_close(b); trace_is(trace); }
  put(sec, "tsp/enabled", "0,0\n");
  port_text("port.id=x/y\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && trace_is("t:2,0 t:2,1")); br_bright_close(b); trace_is(trace); }
  // the port's own words: another folder prefix, IC name and wake file (the default folder is not looked at)
  put(sec, "tsp/enabled", "0,0\n");
  o.touch_dir = mine;
  port_text("touch.wake_prefix=tp\ntouch.ic_name=my_touch\ntouch.wake_node=wake\n");
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && get(mine, "tp0/wake") == 2 && trace_is("t:2,0 t:2,1")); br_bright_close(b); trace_is(trace); }
  put(mine, "tp0/wake", "0,0\n");
  // the default words find nothing in that folder
  port_text("port.id=x/y\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 0 && get(mine, "tp0/wake") == 0 && strstr(said, "no sec_touchscreen IC under")); br_bright_close(b); trace_is(trace); }
  // one word of the three is not the file's: nothing is found
  port_text("touch.wake_prefix=tp\ntouch.ic_name=other\ntouch.wake_node=wake\n");
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 0 && strstr(said, "no other IC under")); br_bright_close(b); trace_is(trace); }
  // an empty word = this phone has no such touch IC: left alone, said
  static const char *const empties[] = { "touch.wake_prefix=\n", "touch.ic_name=\n", "touch.wake_node=\n", "touch.wake_dir=\n" };
  for (unsigned k = 0; k < 4; k++) {
    port_text(empties[k]);
    said[0] = 0;
    o.touch_dir = k == 3 ? NULL : sec;                                        // an empty wake_dir is for the port's own dir (an explicit one wins)
    b = br_bright_open(&o);
    CHECK(b != NULL);
    if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 0 && strstr(said, "names no touch IC") && get(sec, "tsp/enabled") != 2 && trace_is("")); br_bright_close(b); trace_is(trace); }
  }
  // the folder of the port (the explicit one in the options wins)
  o.touch_dir = NULL;
  port_text("touch.wake_dir=/sys/class/zz_no_such_class\n");
  said[0] = 0;
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 0 && strstr(said, "under /sys/class/zz_no_such_class")); br_bright_close(b); trace_is(trace); }
  o.touch_dir = sec;
  put(sec, "tsp/enabled", "0,0\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && trace_is("t:2,0 t:2,1")); br_bright_close(b); trace_is(trace); }
  // a word of the wrong shape: said, and the code's own word is used
  port_text("touch.wake_prefix=TSP\ntouch.wake_node=En_abled\n");
  said[0] = 0;
  put(sec, "tsp/enabled", "0,0\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.touch_nodes == 1 && strstr(said, "touch.wake_prefix")); br_bright_close(b); trace_is(trace); }
  br_log_sink = NULL;
  br_bright_trace = NULL;
  br_port_clear();
  char command[400];
  snprintf(command, sizeof command, "rm -rf %s", tmp);
  CHECK(system(command) == 0);
}

static void test_port_sensor(void)
{
  char tmp[] = "/tmp/asoft-sport-XXXXXX", panel[300], input[300];
  CHECK(mkdtemp(tmp) != NULL);
  snprintf(panel, sizeof panel, "%s/panel", tmp);
  snprintf(input, sizeof input, "%s/input", tmp);
  mkdir(panel, 0755); mkdir(input, 0755);
  put(panel, "max_brightness", "255\n"); put(panel, "brightness", "100\n");
  br_bright_options o = { .backlight_dir = tmp, .input_dir = input, .no_touch = true };
  br_bright_info i;
  br_bright *b;
  br_log_sink = on_said;
  // the light sensor's name and the scale: the code's own without a port or a key
  br_port_clear();
  said[0] = 0;
  b = br_bright_open(&o);
  CHECK(b != NULL);
  if (b) { br_bright_info_get(b, &i); CHECK(!i.als && i.als_scale == 1000 && strstr(said, "no input device named als_rear under")); br_bright_close(b); }
  port_text("port.id=x/y\n");
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 1000 && strstr(said, "named als_rear")); br_bright_close(b); }
  load_golden();
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 1000 && strstr(said, "named als_rear")); br_bright_close(b); }
  // the port's name and scale
  port_text("sensors.als_name=my_als\nsensors.als_scale=2500\n");
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 2500 && strstr(said, "named my_als") && !strstr(said, "als_rear")); br_bright_close(b); }
  // the options win (the environment's ONEIOS_ALS_SCALE, a caller's name)
  o.als_millilux_per_count = 700;
  o.als_name = "caller_als";
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 700 && strstr(said, "named caller_als")); br_bright_close(b); }
  o.als_millilux_per_count = 0;
  o.als_name = NULL;
  // an empty name = no light sensor on this phone: no look for one
  port_text("sensors.als_name=\nsensors.als_scale=\n");
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(!i.als && i.als_scale == 1000 && strstr(said, "no light sensor on this phone") && !strstr(said, "no input device named")); br_bright_close(b); }
  // bad values: said, and the code's own are used
  port_text("sensors.als_name=a\nsensors.als_scale=0\n");
  said[0] = 0;
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 1000 && strstr(said, "sensors.als_scale") && strstr(said, "sensors.als_name") && strstr(said, "named als_rear")); br_bright_close(b); }
  port_text("sensors.als_scale=1000001\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 1000); br_bright_close(b); }
  port_text("sensors.als_scale=1000000\n");
  b = br_bright_open(&o);
  if (b) { br_bright_info_get(b, &i); CHECK(i.als_scale == 1000000); br_bright_close(b); }
  br_log_sink = NULL;
  br_port_clear();
  char command[400];
  snprintf(command, sizeof command, "rm -rf %s", tmp);
  CHECK(system(command) == 0);
}

int main(void)
{
  test_curve();
  test_als();
  test_session();
  test_touch();
  test_port_ceiling();
  test_port_touch();
  test_port_sensor();
  printf("brightness: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
