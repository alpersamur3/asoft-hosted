// SPDX-License-Identifier: MIT
// Host tests of the port file's reader and store (bridges/port.h): every refusal of the strict reader, ABSENT / EMPTY / SET / BAD
// for each kind of accessor, the shapes, and the golden file (tests/golden-s25.port.conf, a copy of the contract's) against the
// ranges and shapes this engine gives each of its keys.
#include "bridges/port.h"
#include "bridges/bridges.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failed;
#define CHECK(cond) do { checks++; if (!(cond)) { failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static char logged[2048];
static unsigned log_lines;
static void on_log(int level, const char *line)
{
  (void)level;
  log_lines++;
  size_t n = strlen(logged);
  snprintf(logged + n, sizeof logged - n, "%s\n", line);
}
static void log_reset(void) { logged[0] = 0; log_lines = 0; }

static int load(const char *text, char *why) { return br_port_load_text(text, strlen(text), why, 160); }

// The text must be refused, with a reason that holds `reason` (and "line N" when line is not 0).
static void refused(const char *text, unsigned line, const char *reason)
{
  char why[160] = "", want[32];
  CHECK(load(text, why) == -1);
  snprintf(want, sizeof want, "line %u: ", line);
  CHECK(strstr(why, reason) != NULL && (!line || !strncmp(why, want, strlen(want))));
  if (!strstr(why, reason)) fprintf(stderr, "  refusal was \"%s\", wanted \"%s\"\n", why, reason);
}

static void test_reader(void)
{
  char why[160];
  br_port_clear();
  CHECK(!br_port_loaded() && br_port_count() == 0 && br_port_path() == NULL);
  CHECK(load("panel.width=1440\n", why) == 0 && br_port_loaded() && br_port_count() == 1);
  CHECK(load("port.format=1\npanel.hz=120\nthermal.heat=\n", why) == 0 && br_port_count() == 3);
  CHECK(load("a.b=aZ09_./:@+,-\n", why) == 0);                         // every character a value may hold
  CHECK(load("a.b=\n", why) == 0 && br_port_count() == 1);              // an empty value is a value

  // not a line of key=value
  refused("panel.width=1440", 1, "no end of line");
  refused("panel.width=1440\npanel.hz=120", 2, "no end of line");
  refused("panel.width=1440\n\npanel.hz=120\n", 2, "empty line");
  refused("\n", 1, "empty line");
  refused("# a comment\n", 1, "not key=value");
  refused("panel.width\n", 1, "not key=value");
  refused("# a=b\n", 1, "bad key");
  refused("panel.width = 1440\n", 1, "bad key");
  refused("panel.width= 1440\n", 1, "bad character");
  refused("panel.width=1440\r\n", 1, "bad character");                  // CRLF is not LF
  // keys
  static const char *const bad_keys[] = { "Panel.width", "panel", "panel.", ".width", "panel.width.x", "1panel.width", "panel.1width", "pa nel.width",
                                          "pa-nel.width", "panel.wi-dth", "panel..width", "panel/width", "", "panel.wïdth",
                                          "a23456789012345678901234567890123456789012345678901234567890123.b" };
  for (unsigned i = 0; i < sizeof bad_keys / sizeof *bad_keys; i++) {
    char text[200];
    snprintf(text, sizeof text, "x.y=1\n%s=1\n", bad_keys[i]);
    refused(text, 2, "bad key");
  }
  CHECK(load("p_1.w_2=1\n", why) == 0);                                // letters, digits and '_' after the first letter
  // value characters: each one refused
  static const char refused_chars[] = " \"'$`;|&*?\\<>()#!=%~[]{}^\t\r\x01\x7f\xc3";
  for (unsigned i = 0; i < sizeof refused_chars - 1; i++) {
    char text[32];
    snprintf(text, sizeof text, "x.y=a%cb\n", refused_chars[i]);
    refused(text, 1, "bad character");
  }
  {
    const char with_nul[] = "x.y=a\0b\n";
    CHECK(br_port_load_text(with_nul, sizeof with_nul - 1, why, sizeof why) == -1 && strstr(why, "bad character"));
  }
  // duplicate key
  refused("a.b=1\nc.d=2\na.b=3\n", 3, "duplicate key");
  refused("a.b=1\na.b=1\n", 2, "duplicate key");
  // lengths: a value of 600 characters, a line of 650
  {
    static char text[1500], value[700];
    memset(value, 'v', sizeof value);
    snprintf(text, sizeof text, "a.b=%.600s\n", value);
    CHECK(load(text, why) == 0);
    snprintf(text, sizeof text, "a.b=%.601s\n", value);
    refused(text, 1, "value too long");
    // a line of exactly 650 cannot be made with a value of at most 600 unless the key is long: 49 + '=' + 600
    char key[64];
    memset(key, 'k', 47);
    memcpy(key + 47, ".b", 3);                                           // 47 letters, a dot, one letter: 49
    snprintf(text, sizeof text, "%s=%.600s\n", key, value);
    CHECK(load(text, why) == 0);                                        // 650 characters, ok
    memset(key, 'k', 60);
    memcpy(key + 60, ".b", 3);                                          // 62 characters: 62 + 1 + 600 = 663
    snprintf(text, sizeof text, "%s=%.600s\n", key, value);
    refused(text, 1, "line too long");
  }
  // lines: 120 are fine, 121 are not
  {
    static char text[4000];
    size_t n = 0;
    for (unsigned i = 1; i <= 121; i++) {
      n += (size_t)snprintf(text + n, sizeof text - n, "a.k%u=1\n", i);
      if (i == 120) CHECK(load(text, why) == 0 && br_port_count() == 120);
    }
    refused(text, 121, "too many lines");
  }
  // bytes: 8192 are fine, 8193 are not
  {
    static char text[9000], value[600];
    memset(value, 'x', sizeof value);
    size_t n = 0;
    for (unsigned i = 1; n + 540 < 8192; i++) n += (size_t)snprintf(text + n, sizeof text - n, "a.k%u=%.500s\n", i, value);
    // the last line takes up what is left, exactly
    size_t left = 8192 - n;
    CHECK(left > 8 && left < 600);
    n += (size_t)snprintf(text + n, sizeof text - n, "a.z=%.*s\n", (int)(left - 5), value);
    CHECK(n == 8192);
    CHECK(br_port_load_text(text, n, why, sizeof why) == 0);
    text[n - 1] = 'y';
    text[n] = '\n';
    CHECK(br_port_load_text(text, n + 1, why, sizeof why) == -1 && strstr(why, "file too big"));
  }
  // nothing in it, and a file of another version
  CHECK(br_port_load_text("", 0, why, sizeof why) == -1 && strstr(why, "empty file"));
  refused("port.format=3\n", 0, "another version");
  refused("a.b=1\nport.format=\n", 0, "another version");
  refused("port.format=0\n", 0, "another version");
  CHECK(load("port.format=1\n", why) == 0);
  CHECK(load("port.format=2\nthermal.zone_skin=quiet_therm\n", why) == 0);               // format 2 is format 1 plus thermal.zone_skin

  // a refused file leaves the port that was there
  CHECK(load("a.b=first\n", why) == 0);
  CHECK(load("a.b=second\nbad line\n", why) == -1);
  const char *v = NULL;
  CHECK(br_port_get("a.b", &v) == BR_PORT_SET && !strcmp(v, "first"));
  CHECK(load("c.d=third\n", why) == 0 && br_port_get("a.b", &v) == BR_PORT_ABSENT && v == NULL && br_port_get("c.d", &v) == BR_PORT_SET);
  br_port_clear();
  CHECK(!br_port_loaded() && br_port_get("c.d", &v) == BR_PORT_ABSENT);
}

static void test_files(void)
{
  char dir[] = "/tmp/asoft-port-XXXXXX", path[300], why[160];
  CHECK(mkdtemp(dir) != NULL);
  snprintf(path, sizeof path, "%s/port.conf", dir);
  FILE *f = fopen(path, "w");
  CHECK(f != NULL);
  fputs("port.id=test/phone\npanel.width=1080\n", f);
  fclose(f);
  CHECK(br_port_load(path, why, sizeof why) == 0 && br_port_count() == 2 && !strcmp(br_port_path(), path));
  const char *v = NULL;
  CHECK(br_port_get("port.id", &v) == BR_PORT_SET && !strcmp(v, "test/phone"));
  char missing[320];
  snprintf(missing, sizeof missing, "%s/none.conf", dir);
  CHECK(br_port_load(missing, why, sizeof why) == -1 && strstr(why, "cannot read") && br_port_count() == 2);
  CHECK(br_port_load(dir, why, sizeof why) == -1 && strstr(why, "cannot read"));        // a folder
  f = fopen(path, "w");
  for (unsigned i = 0; i < 20; i++) fprintf(f, "a.k%u=%.500s\n", i, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
  fclose(f);
  CHECK(br_port_load(path, why, sizeof why) == -1 && strstr(why, "file too big"));
  // the test tools' way in: ASOFT_PORT
  br_port_clear();
  unsetenv("ASOFT_PORT");
  CHECK(br_port_load_env() == 0 && !br_port_loaded());
  setenv("ASOFT_PORT", "", 1);
  CHECK(br_port_load_env() == 0 && !br_port_loaded());
  f = fopen(path, "w");
  fputs("port.id=test/phone\npanel.width=1080\n", f);
  fclose(f);
  setenv("ASOFT_PORT", path, 1);
  CHECK(br_port_load_env() == 0 && br_port_loaded() && br_port_count() == 2);
  br_port_clear();
  f = fopen(path, "w");
  fputs("not a port file\n", f);
  fclose(f);
  CHECK(br_port_load_env() == -1 && !br_port_loaded());
  setenv("ASOFT_PORT", missing, 1);
  CHECK(br_port_load_env() == -1 && !br_port_loaded());
  unsetenv("ASOFT_PORT");
  unlink(path);
  rmdir(dir);
  br_port_clear();
}

static void test_accessors(void)
{
  char why[160];
  const char *s = NULL;
  long n = 0, list[16];
  unsigned count = 0;
  char words[4][BR_PORT_ITEM];
  br_port_clear();
  // no port: everything is absent and the caller's own values stand
  CHECK(br_port_get("a.num", &s) == BR_PORT_ABSENT && s == NULL);
  CHECK(br_port_int("a.num", 0, 10, &n) == BR_PORT_ABSENT);
  CHECK(br_port_text("a.txt", BR_SHAPE_ANY, &s) == BR_PORT_ABSENT);
  CHECK(br_port_ints("a.list", 0, 10, 0, 4, list, &count) == BR_PORT_ABSENT);
  CHECK(br_port_words("a.words", BR_SHAPE_ANY, 4, words, &count) == BR_PORT_ABSENT);
  CHECK(!strcmp(br_port_text_or("a.txt", BR_SHAPE_ANY, "built-in"), "built-in") && br_port_int_or("a.num", 0, 10, 7) == 7);

  CHECK(load("a.empty=\na.num=42\na.neg=-5\na.zero=007\na.txt=hello\na.list=1,2,3\na.words=aa,bb\na.big=1234567890\na.dash=-\na.trail=1,2,\n"
             "a.hole=1,,2\na.path=/sys/class/foo/bar\n", why) == 0);
  // ABSENT is not EMPTY
  CHECK(br_port_get("a.none", &s) == BR_PORT_ABSENT && s == NULL);
  CHECK(br_port_get("a.empty", &s) == BR_PORT_EMPTY && s && !*s);
  CHECK(br_port_get("a.txt", &s) == BR_PORT_SET && !strcmp(s, "hello"));
  CHECK(br_port_get("a.txt", NULL) == BR_PORT_SET);
  // integers
  CHECK(br_port_int("a.num", 0, 100, &n) == BR_PORT_SET && n == 42);
  CHECK(br_port_int("a.num", 42, 42, &n) == BR_PORT_SET);
  CHECK(br_port_int("a.neg", -10, 10, &n) == BR_PORT_SET && n == -5);
  CHECK(br_port_int("a.zero", 0, 100, &n) == BR_PORT_SET && n == 7);
  CHECK(br_port_int("a.none", 0, 100, &n) == BR_PORT_ABSENT && n == 7);
  CHECK(br_port_int("a.empty", 0, 100, &n) == BR_PORT_EMPTY && n == 7);
  log_reset();
  br_log_sink = on_log;
  n = 7;
  CHECK(br_port_int("a.num", 0, 41, &n) == BR_PORT_BAD && n == 7);       // out of range: said once, not twice
  CHECK(br_port_int("a.num", 0, 41, &n) == BR_PORT_BAD && log_lines == 1 && strstr(logged, "a.num=\"42\"") && strstr(logged, "0 to 41"));
  CHECK(br_port_int("a.num", 43, 100, &n) == BR_PORT_BAD && log_lines == 1);
  CHECK(br_port_int("a.txt", 0, 100, &n) == BR_PORT_BAD && log_lines == 2);
  CHECK(br_port_int("a.big", 0, 2000000000, &n) == BR_PORT_BAD);        // ten digits: too many
  CHECK(br_port_int("a.dash", -5, 5, &n) == BR_PORT_BAD);
  br_log_sink = NULL;
  CHECK(br_port_int_or("a.num", 0, 100, 1) == 42 && br_port_int_or("a.num", 0, 10, 1) == 1 && br_port_int_or("a.empty", 0, 10, 1) == 1 && br_port_int_or("a.none", 0, 10, 1) == 1);
  // text, by shape
  CHECK(br_port_text("a.txt", BR_SHAPE_ANY, &s) == BR_PORT_SET && !strcmp(s, "hello"));
  CHECK(br_port_text("a.empty", BR_SHAPE_SYS_NODE, &s) == BR_PORT_EMPTY);
  CHECK(br_port_text("a.none", BR_SHAPE_SYS_NODE, &s) == BR_PORT_ABSENT);
  CHECK(br_port_text("a.txt", BR_SHAPE_SYS_NODE, &s) == BR_PORT_BAD);
  CHECK(br_port_text("a.path", BR_SHAPE_CLASS_ENTRY, &s) == BR_PORT_SET && !strcmp(s, "/sys/class/foo/bar"));
  CHECK(!strcmp(br_port_text_or("a.path", BR_SHAPE_CLASS_ENTRY, "x"), "/sys/class/foo/bar") && !strcmp(br_port_text_or("a.empty", BR_SHAPE_ANY, "x"), "") &&
        !strcmp(br_port_text_or("a.none", BR_SHAPE_ANY, "x"), "x") && !strcmp(br_port_text_or("a.path", BR_SHAPE_DEV_NODE, "x"), "x"));
  // lists of numbers
  CHECK(br_port_ints("a.list", 0, 10, 0, 4, list, &count) == BR_PORT_SET && count == 3 && list[0] == 1 && list[1] == 2 && list[2] == 3);
  CHECK(br_port_ints("a.list", 0, 10, 3, 3, list, &count) == BR_PORT_SET && count == 3);
  CHECK(br_port_ints("a.list", 0, 10, 4, 5, list, &count) == BR_PORT_BAD);           // too few
  CHECK(br_port_ints("a.list", 0, 10, 0, 2, list, &count) == BR_PORT_BAD);           // too many
  CHECK(br_port_ints("a.list", 0, 2, 0, 4, list, &count) == BR_PORT_BAD);            // an item out of range
  CHECK(br_port_ints("a.num", 0, 100, 1, 1, list, &count) == BR_PORT_SET && count == 1 && list[0] == 42);
  CHECK(br_port_ints("a.empty", 0, 10, 2, 4, list, &count) == BR_PORT_EMPTY && count == 0);    // empty is not "too few"
  CHECK(br_port_ints("a.none", 0, 10, 0, 4, list, &count) == BR_PORT_ABSENT);
  CHECK(br_port_ints("a.trail", 0, 10, 0, 4, list, &count) == BR_PORT_BAD);          // an empty item
  CHECK(br_port_ints("a.hole", 0, 10, 0, 4, list, &count) == BR_PORT_BAD);
  // lists of words
  CHECK(br_port_words("a.words", BR_SHAPE_SNAKE32, 4, words, &count) == BR_PORT_SET && count == 2 && !strcmp(words[0], "aa") && !strcmp(words[1], "bb"));
  CHECK(br_port_words("a.words", BR_SHAPE_SNAKE32, 1, words, &count) == BR_PORT_BAD);
  CHECK(br_port_words("a.hole", BR_SHAPE_ANY, 4, words, &count) == BR_PORT_BAD);
  CHECK(br_port_words("a.words", BR_SHAPE_DEV_NODE, 4, words, &count) == BR_PORT_BAD);
  CHECK(br_port_words("a.empty", BR_SHAPE_ANY, 4, words, &count) == BR_PORT_EMPTY && count == 0);
  CHECK(br_port_words("a.none", BR_SHAPE_ANY, 4, words, &count) == BR_PORT_ABSENT);
  // unknown keys: all of the above are, none of the contract's are
  CHECK(br_port_unknown_count() == 12 && !strcmp(br_port_unknown(0), "a.empty") && br_port_unknown(12) == NULL);
  CHECK(load("panel.width=1\nx.y=2\nthermal.skin=3\nq.r=4\n", why) == 0 && br_port_unknown_count() == 2 && !strcmp(br_port_unknown(0), "x.y") && !strcmp(br_port_unknown(1), "q.r"));
  br_port_clear();
  CHECK(br_port_unknown_count() == 0 && br_port_unknown(0) == NULL);
}

static void test_shapes(void)
{
  static const struct { br_port_shape shape; const char *good[6], *bad[10]; } t[] = {
    { BR_SHAPE_ZONE, { "cpu-", "cpuss-", "ddr", "xo-therm", "ab", "a_b-c" }, { "", "c", "Cpu-", "-cpu", "1cpu", "cpu.0", "a234567890123456789012345678901234", "cpu 0" } },
    { BR_SHAPE_SYS_NODE, { "/sys/class/sec/sec-ap-thermistor/temperature", "/sys/class/power_supply/battery/lrp", "/sys/a", "/sys/a.b/c_d-e", NULL, NULL },
      { "", "/sys", "/sys/", "/sys/a/", "/sys//a", "/sys/../etc", "/sys/a/..", "/etc/passwd", "sys/a", "/sys/a b" } },
    { BR_SHAPE_SNAKE32, { "battery_cycle", "enabled", "ab", "a_1", NULL, NULL }, { "", "a", "Battery", "1abc", "a-b", "a.b", "a2345678901234567890123456789012345", "a b" } },
    { BR_SHAPE_SNAKE31, { "default", "ab", "a2345678901234567890123456789ab", NULL, NULL, NULL }, { "", "a", "a23456789012345678901234567890ab", "Default", "a-b", "1a", "x y", NULL } },
    { BR_SHAPE_POWER_NODE, { "/sys/class/power_supply/battery/siop_level", "/sys/class/power_supply/bms/charge_cap.x", "/sys/class/power_supply/a-b/c_d", NULL, NULL, NULL },
      { "", "/sys/class/power_supply/battery", "/sys/class/power_supply/battery/", "/sys/class/power_supply//x", "/sys/class/power_supply/../x/y", "/sys/class/power/battery/x", "/sys/class/power_supply/a/b/c", "/sys/class/power_supply/./x" } },
    { BR_SHAPE_INPUT_NAME, { "als_rear", "sec_touchscreen", "sec_vibrator_inputff", "a.b-c_D", "ab", NULL }, { "", "a", "a b", "a/b", "a,b", "a23456789012345678901234567890123456789012", NULL, NULL } },
    { BR_SHAPE_CLASS_DIR, { "/sys/class/sec", "/sys/class/a-b", NULL, NULL, NULL, NULL }, { "", "/sys/class", "/sys/class/", "/sys/class/a/b", "/sys/class//a", "/sys/devices/a", "/sys/class/..", NULL } },
    { BR_SHAPE_CLASS_ENTRY, { "/sys/class/kgsl/kgsl-3d0", "/sys/class/a/b", NULL, NULL, NULL, NULL }, { "", "/sys/class/kgsl", "/sys/class/kgsl/", "/sys/class/a/b/c", "/sys/class/a/..", "/sys/class//b", NULL, NULL } },
    { BR_SHAPE_DEV_NODE, { "/dev/kgsl-3d0", "/dev/a", "/dev/a_b-c9", NULL, NULL, NULL }, { "", "/dev/", "/dev", "/dev/A", "/dev/a/b", "/dev/a.b", "dev/a", "/dev/a b" } },
    { BR_SHAPE_PREFIX16, { "tsp", "a", "tp_0", "1234567890123456", NULL, NULL }, { "", "12345678901234567", "TSP", "a-b", "a.b", "a b", NULL, NULL } },
    { BR_SHAPE_HOST_FILE, { "/mnt/vendor/efs/bluetooth/bt_addr", "/vendor/etc/bt_addr", "/data/misc/bluedroid/addr", "/sys/class/a/addr", NULL, NULL },
      { "", "/etc/bt_addr", "/mnt", "/mnt/", "/mnt/a/", "/mnt//a", "/mnt/../x", "/mnt/a b" } },
    { BR_SHAPE_IFNAME, { "wlan0", "wlan1", "ab", "a_b.c-d", "a23456789012345", NULL }, { "", "a", "Wlan0", "0wlan", "a2345678901234567", "a b", "a/b", NULL } },
    { BR_SHAPE_ANY, { "x", "anything", "/sys/a", "a=b", NULL, NULL }, { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL } },
  };
  for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
    for (unsigned k = 0; k < 6; k++) if (t[i].good[k]) { if (!br_port_shape_ok(t[i].shape, t[i].good[k])) fprintf(stderr, "  shape %u should take \"%s\"\n", i, t[i].good[k]); CHECK(br_port_shape_ok(t[i].shape, t[i].good[k])); }
    for (unsigned k = 0; k < 10; k++) if (t[i].bad[k]) { if (br_port_shape_ok(t[i].shape, t[i].bad[k])) fprintf(stderr, "  shape %u should refuse \"%s\"\n", i, t[i].bad[k]); CHECK(!br_port_shape_ok(t[i].shape, t[i].bad[k])); }
  }
}

// ---- the golden file: every key of it, with the range or shape the engine reads it by -----------------
typedef enum { K_INT, K_INTS, K_TEXT, K_WORDS, K_SCRIPT } kind;
static const struct { const char *key; kind kind; long lo, hi; unsigned nmin, nmax; br_port_shape shape; const char *value; } keys[] = {
  { "port.format", K_INT, 1, 2, 0, 0, 0, "1" }, { "port.id", K_SCRIPT, 0, 0, 0, 0, 0, "samsung/pa3q" }, { "port.device", K_SCRIPT, 0, 0, 0, 0, 0, "pa3q" },
  { "port.soc", K_SCRIPT, 0, 0, 0, 0, 0, "SM8750" },
  { "panel.width", K_INT, 240, 8000, 0, 0, 0, "1440" }, { "panel.height", K_INT, 240, 8000, 0, 0, 0, "3120" }, { "panel.hz", K_INT, 24, 240, 0, 0, 0, "120" },
  { "panel.scale", K_INT, 1, 5, 0, 0, 0, "3" },
  { "thermal.zone_cpu", K_WORDS, 0, 0, 0, 6, BR_SHAPE_ZONE, "cpu-,cpuss-" }, { "thermal.zone_gpu", K_WORDS, 0, 0, 0, 6, BR_SHAPE_ZONE, "gpuss-" },
  { "thermal.zone_ddr", K_WORDS, 0, 0, 0, 6, BR_SHAPE_ZONE, "ddr" }, { "thermal.zone_xo", K_WORDS, 0, 0, 0, 6, BR_SHAPE_ZONE, "xo-therm" },
  { "thermal.zone_skin", K_WORDS, 0, 0, 0, 6, BR_SHAPE_ZONE, "" },                  // the S25 has its case nodes: no zone is the case sensor
  { "thermal.case_board", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SYS_NODE, "/sys/class/sec/sec-ap-thermistor/temperature" },
  { "thermal.case_charger", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SYS_NODE, "/sys/class/power_supply/battery/lrp" },
  { "thermal.skin", K_INTS, 300, 650, 5, 5, 0, "430,450,470,500,540" }, { "thermal.skin_hyst", K_INT, 0, 100, 0, 0, 0, "20" }, { "thermal.skin_on_power", K_INT, 0, 60, 0, 0, 0, "20" },
  { "thermal.soc", K_INTS, 800, 1300, 2, 2, 0, "1100,1150" }, { "thermal.soc_hyst", K_INT, 0, 100, 0, 0, 0, "30" }, { "thermal.battery", K_INTS, 350, 600, 2, 2, 0, "450,500" },
  { "thermal.battery_hyst", K_INT, 0, 100, 0, 0, 0, "20" }, { "thermal.skin_step_from", K_WORDS, 0, 0, 3, 3, BR_SHAPE_SNAKE32, "heavy,trapping,sleeping" },
  { "thermal.step_util", K_INTS, 10, 100, 4, 4, 0, "100,100,70,50" }, { "thermal.heat", K_SCRIPT, 0, 0, 0, 0, 0,
    "38:100:0:60,39:100:0:40,40:100:0:20,41:100:0:10,42:100:0:0,44:93:1:0,45:85:3:0,46:75:5:0,47:65:8:0,48:57:10:0,49:51:12:0" },
  { "thermal.heat_hyst", K_INT, 0, 50, 0, 0, 0, "5" },
  { "battery.cycle_node", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE32, "battery_cycle" }, { "battery.charge_limit", K_TEXT, 0, 0, 0, 0, BR_SHAPE_POWER_NODE, "/sys/class/power_supply/battery/siop_level" },
  { "brightness.halve_at", K_INTS, 2, 1000000, 0, 4, 0, "510,51000,12750" }, { "sensors.als_name", K_TEXT, 0, 0, 0, 0, BR_SHAPE_INPUT_NAME, "als_rear" },
  { "sensors.als_scale", K_INT, 1, 1000000, 0, 0, 0, "1000" },
  { "touch.wake_dir", K_TEXT, 0, 0, 0, 0, BR_SHAPE_CLASS_DIR, "/sys/class/sec" }, { "touch.wake_prefix", K_TEXT, 0, 0, 0, 0, BR_SHAPE_PREFIX16, "tsp" },
  { "touch.ic_name", K_TEXT, 0, 0, 0, 0, BR_SHAPE_INPUT_NAME, "sec_touchscreen" }, { "touch.wake_node", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE32, "enabled" },
  { "haptics.device_name", K_TEXT, 0, 0, 0, 0, BR_SHAPE_INPUT_NAME, "sec_vibrator_inputff" },
  { "gpu.dev", K_TEXT, 0, 0, 0, 0, BR_SHAPE_DEV_NODE, "/dev/kgsl-3d0" }, { "gpu.sysfs", K_TEXT, 0, 0, 0, 0, BR_SHAPE_CLASS_ENTRY, "/sys/class/kgsl/kgsl-3d0" },
  { "clocks.cpu_limit_dir", K_SCRIPT, 0, 0, 0, 0, 0, "/sys/devices/system/cpu/cpufreq_limit" }, { "clocks.gpu_cap", K_SCRIPT, 0, 0, 0, 0, 0, "/sys/kernel/gpu/gpu_max_clock" },
  { "clocks.gpu_cap_table", K_SCRIPT, 0, 0, 0, 0, 0, "/sys/kernel/gpu/gpu_freq_table" }, { "watchdog.devices", K_SCRIPT, 0, 0, 0, 0, 0, "/dev/watchdog,/dev/softdog" },
  { "back.composer", K_SCRIPT, 0, 0, 0, 0, 0, "vendor.qti.hardware.display.composer,vendor.hwcomposer-3" }, { "back.restart_services", K_SCRIPT, 0, 0, 0, 0, 0, "perfmond" },
  { "back.zygote_extra", K_SCRIPT, 0, 0, 0, 0, 0, "zygote_next" }, { "back.launcher", K_SCRIPT, 0, 0, 0, 0, 0, "com.sec.android.app.launcher" },
  { "bluetooth.address_file", K_TEXT, 0, 0, 0, 0, BR_SHAPE_HOST_FILE, "/mnt/vendor/efs/bluetooth/bt_addr" }, { "bluetooth.hal", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE32, "hidl" },
  { "bluetooth.hidl_max", K_TEXT, 0, 0, 0, 0, BR_SHAPE_ANY, "1.1" }, { "bluetooth.hal_instance", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE31, "default" },
  { "wifi.interface", K_TEXT, 0, 0, 0, 0, BR_SHAPE_IFNAME, "wlan0" }, { "wifi.supplicant", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE32, "aidl" },
  { "wifi.supplicant_instance", K_TEXT, 0, 0, 0, 0, BR_SHAPE_SNAKE31, "default" },
  { "modem.bind_nas", K_INT, 0, 255, 0, 0, 0, "69" }, { "modem.bind_voice", K_INT, 0, 255, 0, 0, 0, "68" }, { "modem.bind_wms", K_INT, 0, 255, 0, 0, 0, "76" },
  { "modem.bind_pbm", K_INT, 0, 255, 0, 0, 0, "26" }, { "modem.bind_wds", K_INT, 0, 255, 0, 0, 0, "175" },
};

static const char *golden_path(void)
{
  static const char *const where[] = { "tests/golden-s25.port.conf", "../tests/golden-s25.port.conf", "../bridges/tests/golden-s25.port.conf" };
  for (unsigned i = 0; i < 3; i++) if (access(where[i], R_OK) == 0) return where[i];
  return NULL;
}

static void test_golden(void)
{
  char why[160];
  const char *path = golden_path();
  CHECK(path != NULL);
  if (!path) return;
  br_port_clear();
  CHECK(br_port_load(path, why, sizeof why) == 0);
  if (!br_port_loaded()) return;
  CHECK(br_port_count() == sizeof keys / sizeof *keys && br_port_count() == 58 && br_port_unknown_count() == 0);
  log_reset();
  br_log_sink = on_log;
  for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) {
    const char *v = NULL, *key = keys[i].key;
    long n = 0, list[16];
    unsigned count = 0;
    char words[6][BR_PORT_ITEM];
    const bool empty = !keys[i].value[0];                                          // a key the S25 leaves empty: "the phone has none"
    CHECK(br_port_get(key, &v) == (empty ? BR_PORT_EMPTY : BR_PORT_SET) && !strcmp(v, keys[i].value));      // the very text the contract has
    br_port_state st = BR_PORT_BAD;
    switch (keys[i].kind) {
    case K_INT: st = br_port_int(key, keys[i].lo, keys[i].hi, &n); CHECK(n == strtol(keys[i].value, NULL, 10)); break;
    case K_INTS: st = br_port_ints(key, keys[i].lo, keys[i].hi, keys[i].nmin, keys[i].nmax, list, &count); CHECK(count >= keys[i].nmin); break;
    case K_TEXT: st = br_port_text(key, keys[i].shape, &v); CHECK(!strcmp(v, keys[i].value)); break;
    case K_WORDS: st = br_port_words(key, keys[i].shape, keys[i].nmax, words, &count); CHECK(count >= keys[i].nmin && (empty || count >= 1)); break;
    case K_SCRIPT: st = BR_PORT_SET; break;                                        // read by the scripts, or by a site's own parser (thermal.heat)
    }
    if (st != (empty ? BR_PORT_EMPTY : BR_PORT_SET)) fprintf(stderr, "  %s is not taken by its accessor\n", key);
    CHECK(st == (empty ? BR_PORT_EMPTY : BR_PORT_SET) || (keys[i].kind == K_SCRIPT && st == BR_PORT_SET));
  }
  CHECK(log_lines == 0);                                                           // no key of the golden file is "bad" for this engine
  br_log_sink = NULL;
  br_port_clear();
}

static void test_report(void)
{
  char why[160];
  const char *v;
  long n;
  br_port_clear();
  br_log_sink = on_log;
  log_reset();
  br_port_report();                                                          // no port: nothing to say
  CHECK(log_lines == 0);
  CHECK(load("a.one=1\na.two=2\na.three=3\na.four=4\n", why) == 0);
  CHECK(br_port_get("a.one", &v) == BR_PORT_SET && br_port_int("a.three", 0, 9, &n) == BR_PORT_SET && br_port_get("a.none", &v) == BR_PORT_ABSENT);
  br_port_report();
  CHECK(log_lines == 1 && strstr(logged, "port: 2 of 4 keys read so far: a.one a.three") && !strstr(logged, "a.two") && !strstr(logged, "a.none"));
  // a long list goes over more than one line, none of them cut
  log_reset();
  const char *path = golden_path();
  CHECK(path && br_port_load(path, why, sizeof why) == 0);
  for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) (void)br_port_get(keys[i].key, &v);
  br_port_report();
  CHECK(log_lines >= 3 && strstr(logged, "port: 58 of 58 keys read so far: port.format") && strstr(logged, "modem.bind_wds") && strstr(logged, "port: ..."));
  br_log_sink = NULL;
  br_port_clear();
}

int main(void)
{
  test_reader();
  test_files();
  test_accessors();
  test_shapes();
  test_golden();
  test_report();
  br_port_clear();
  printf("port: %d checks, %d failed\n", checks, failed);
  return failed ? 1 : 0;
}
