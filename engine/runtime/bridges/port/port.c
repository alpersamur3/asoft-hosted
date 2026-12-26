// SPDX-License-Identifier: MIT
// The port file's reader and store (bridges/port.h has the format and what ABSENT and EMPTY mean).
#include "bridges/port.h"
#include "bridges/bridges.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *key, *value; int warned, used; } entry;

typedef struct {
  char *text;                                 // the file's bytes; keys and values point into it, each ended by a NUL
  entry e[BR_PORT_MAX_LINES];
  unsigned n;
  unsigned unknown[BR_PORT_MAX_LINES];        // indexes into e
  unsigned nunknown;
  char path[256];
} store;

static store *the;

// The keys this engine and the scripts know. A key outside this list is kept (and named once at load) but nothing reads it.
static const char *const known[] = {
  "port.format", "port.id", "port.device", "port.soc",
  "panel.width", "panel.height", "panel.hz", "panel.scale",
  "thermal.zone_cpu", "thermal.zone_gpu", "thermal.zone_ddr", "thermal.zone_xo", "thermal.zone_skin", "thermal.case_board", "thermal.case_charger",
  "thermal.skin", "thermal.skin_hyst", "thermal.skin_on_power", "thermal.soc", "thermal.soc_hyst", "thermal.battery",
  "thermal.battery_hyst", "thermal.skin_step_from", "thermal.step_util", "thermal.heat", "thermal.heat_hyst",
  "battery.cycle_node", "battery.charge_limit", "brightness.halve_at", "sensors.als_name", "sensors.als_scale",
  "touch.wake_dir", "touch.wake_prefix", "touch.ic_name", "touch.wake_node", "touch.wake_gesture", "haptics.device_name", "gpu.dev", "gpu.sysfs",
  "clocks.cpu_limit_dir", "clocks.gpu_cap", "clocks.gpu_cap_table", "watchdog.devices",
  "back.composer", "back.restart_services", "back.zygote_extra", "back.launcher",
  "bluetooth.address_file", "bluetooth.hal", "bluetooth.hidl_max", "bluetooth.hal_instance",
  "wifi.interface", "wifi.supplicant", "wifi.supplicant_instance",
  "modem.bind_nas", "modem.bind_voice", "modem.bind_wms", "modem.bind_pbm", "modem.bind_wds",
};

static bool is_known(const char *key)
{
  for (unsigned i = 0; i < sizeof known / sizeof *known; i++) if (!strcmp(known[i], key)) return true;
  return false;
}

// ---- the reader -----------------------------------------------------------------------------------
static bool lower(char c) { return c >= 'a' && c <= 'z'; }
static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool alnum(char c) { return lower(c) || digit(c) || (c >= 'A' && c <= 'Z'); }

static bool key_ok(const char *k, size_t n)
{
  size_t dot = 0;
  if (n < 3 || n > 63) return false;
  for (size_t i = 0; i < n; i++) {
    if (k[i] == '.') { if (dot || i == 0 || i + 1 == n) return false; dot = i; continue; }
    if (!(lower(k[i]) || digit(k[i]) || k[i] == '_')) return false;
  }
  return dot && lower(k[0]) && lower(k[dot + 1]);
}

static bool value_char(char c)
{
  return alnum(c) || c == '_' || c == '.' || c == '/' || c == ':' || c == '@' || c == '+' || c == ',' || c == '-';
}

static void fail(char *why, size_t size, unsigned line, const char *reason)
{
  if (!size) return;
  if (line) snprintf(why, size, "line %u: %s", line, reason);
  else snprintf(why, size, "%s", reason);
}

static void store_free(store *s)
{
  if (!s) return;
  free(s->text);
  free(s);
}

static store *parse(const char *text, size_t length, char *why, size_t size)
{
  if (length > BR_PORT_MAX_BYTES) { fail(why, size, 0, "file too big (more than 8192 bytes)"); return NULL; }
  if (!length) { fail(why, size, 0, "empty file"); return NULL; }
  store *s = calloc(1, sizeof *s);
  if (!s) { fail(why, size, 0, "no memory"); return NULL; }
  s->text = malloc(length + 1);
  if (!s->text) { free(s); fail(why, size, 0, "no memory"); return NULL; }
  memcpy(s->text, text, length);
  s->text[length] = 0;
  size_t pos = 0;
  unsigned line = 0;
  while (pos < length) {
    char *start = s->text + pos;
    char *nl = memchr(start, '\n', length - pos);
    line++;
    if (!nl) { fail(why, size, line, "no end of line at the end of the file"); goto bad; }
    if (line > BR_PORT_MAX_LINES) { fail(why, size, line, "too many lines (more than 120)"); goto bad; }
    size_t n = (size_t)(nl - start);
    if (!n) { fail(why, size, line, "empty line"); goto bad; }
    if (n > BR_PORT_MAX_LINE) { fail(why, size, line, "line too long (more than 650)"); goto bad; }
    char *eq = memchr(start, '=', n);
    if (!eq) { fail(why, size, line, "not key=value"); goto bad; }
    size_t k = (size_t)(eq - start), v = n - k - 1;
    if (!key_ok(start, k)) { fail(why, size, line, "bad key"); goto bad; }
    if (v > BR_PORT_MAX_VALUE) { fail(why, size, line, "value too long (more than 600)"); goto bad; }
    for (size_t i = 0; i < v; i++)
      if (!value_char(eq[1 + i])) { fail(why, size, line, "bad character in value"); goto bad; }
    *eq = 0;
    *nl = 0;
    for (unsigned i = 0; i < s->n; i++)
      if (!strcmp(s->e[i].key, start)) { fail(why, size, line, "duplicate key"); goto bad; }
    s->e[s->n].key = start;
    s->e[s->n].value = eq + 1;
    if (!is_known(start)) s->unknown[s->nunknown++] = s->n;
    s->n++;
    pos += n + 1;
  }
  // The one setting every consumer must agree on: a file of another version is not read half. Format 2 is format 1 plus
  // thermal.zone_skin; a reader that knows only format 1 refuses a file that says 2.
  for (unsigned i = 0; i < s->n; i++)
    if (!strcmp(s->e[i].key, "port.format") && strcmp(s->e[i].value, "1") && strcmp(s->e[i].value, "2")) { fail(why, size, 0, "port.format is not 1 or 2: another version of the file"); goto bad; }
  return s;
bad:
  store_free(s);
  return NULL;
}

int br_port_load_text(const char *text, size_t length, char *why, size_t size)
{
  if (size) why[0] = 0;
  store *s = parse(text, length, why, size);
  if (!s) return -1;
  s->path[0] = 0;
  store *old = the;
  the = s;
  store_free(old);
  return 0;
}

int br_port_load(const char *path, char *why, size_t size)
{
  if (size) why[0] = 0;
  FILE *f = fopen(path, "rb");
  if (!f) {
    if (size) snprintf(why, size, "cannot read: %s", strerror(errno));
    return -1;
  }
  char *buf = malloc(BR_PORT_MAX_BYTES + 2);
  size_t n = buf ? fread(buf, 1, BR_PORT_MAX_BYTES + 1, f) : 0;
  const int failed = ferror(f);
  fclose(f);
  if (!buf) { fail(why, size, 0, "no memory"); return -1; }
  if (failed) {
    free(buf);
    if (size) snprintf(why, size, "cannot read: %s", strerror(errno));
    return -1;
  }
  store *s = parse(buf, n, why, size);
  free(buf);
  if (!s) return -1;
  snprintf(s->path, sizeof s->path, "%s", path);
  store *old = the;
  the = s;
  store_free(old);
  return 0;
}

int br_port_load_env(void)
{
  const char *path = getenv("ASOFT_PORT");
  char why[160];
  if (!path || !*path) return 0;
  if (br_port_load(path, why, sizeof why)) { fprintf(stderr, "ASOFT_PORT=%s: %s\n", path, why); return -1; }
  return 0;
}

void br_port_clear(void)
{
  store *old = the;
  the = NULL;
  store_free(old);
}

// ---- the store ------------------------------------------------------------------------------------
bool br_port_loaded(void) { return the != NULL; }
unsigned br_port_count(void) { return the ? the->n : 0; }
const char *br_port_path(void) { return the ? the->path : NULL; }
unsigned br_port_unknown_count(void) { return the ? the->nunknown : 0; }
const char *br_port_unknown(unsigned i) { return the && i < the->nunknown ? the->e[the->unknown[i]].key : NULL; }

static entry *find(const char *key)
{
  if (!the) return NULL;
  for (unsigned i = 0; i < the->n; i++)
    if (!strcmp(the->e[i].key, key)) { __atomic_store_n(&the->e[i].used, 1, __ATOMIC_RELAXED); return &the->e[i]; }
  return NULL;
}

void br_port_report(void)
{
  if (!the) return;
  char line[400];
  unsigned used = 0;
  for (unsigned i = 0; i < the->n; i++) used += (unsigned)__atomic_load_n(&the->e[i].used, __ATOMIC_RELAXED);
  size_t n = (size_t)snprintf(line, sizeof line, "port: %u of %u keys read so far:", used, the->n);
  for (unsigned i = 0; i < the->n; i++) {
    if (!__atomic_load_n(&the->e[i].used, __ATOMIC_RELAXED)) continue;
    size_t add = strlen(the->e[i].key) + 2;
    if (n + add >= 380) { br_log(1, "%s", line); n = (size_t)snprintf(line, sizeof line, "port: ..."); }
    n += (size_t)snprintf(line + n, sizeof line - n, " %s", the->e[i].key);
  }
  br_log(1, "%s", line);
}

br_port_state br_port_get(const char *key, const char **value)
{
  entry *e = find(key);
  if (value) *value = e ? e->value : NULL;
  return !e ? BR_PORT_ABSENT : e->value[0] ? BR_PORT_SET : BR_PORT_EMPTY;
}

// Said once per key: the value is there but not usable, and the caller goes on with its own.
static br_port_state bad(entry *e, const char *what)
{
  if (!__atomic_exchange_n(&e->warned, 1, __ATOMIC_RELAXED))
    br_log(0, "port: %s=\"%.60s\" is not %s: this key is left out and the engine's own value is used", e->key, e->value, what);
  return BR_PORT_BAD;
}

static bool number(const char *v, size_t n, long lo, long hi, long *out)
{
  size_t i = 0;
  bool neg = n && v[0] == '-';
  if (neg) i++;
  if (i >= n || n - i > 9) return false;
  long x = 0;
  for (; i < n; i++) {
    if (!digit(v[i])) return false;
    x = x * 10 + (v[i] - '0');
  }
  if (neg) x = -x;
  if (x < lo || x > hi) return false;
  *out = x;
  return true;
}

br_port_state br_port_int(const char *key, long lo, long hi, long *out)
{
  entry *e = find(key);
  if (!e) return BR_PORT_ABSENT;
  if (!e->value[0]) return BR_PORT_EMPTY;
  long x;
  if (!number(e->value, strlen(e->value), lo, hi, &x)) {
    char what[64];
    snprintf(what, sizeof what, "a whole number from %ld to %ld", lo, hi);
    return bad(e, what);
  }
  *out = x;
  return BR_PORT_SET;
}

// ---- shapes ---------------------------------------------------------------------------------------
static bool path_chars(const char *v, size_t max)
{
  size_t n = strlen(v);
  if (n < 2 || n > max || v[0] != '/' || v[n - 1] == '/') return false;
  for (size_t i = 0; i < n; i++) {
    if (!(alnum(v[i]) || v[i] == '_' || v[i] == '.' || v[i] == '/' || v[i] == '-')) return false;
    if (v[i] == '/' && i && v[i - 1] == '/') return false;
    if (v[i] == '.' && i && v[i - 1] == '.') return false;
  }
  return true;
}

// One path part: [A-Za-z0-9_.-]{1,40}, starting with a letter, digit or '_' (so never "." or "..").
static bool part_ok(const char *p, size_t n)
{
  if (!n || n > 40 || !(alnum(p[0]) || p[0] == '_')) return false;
  for (size_t i = 0; i < n; i++) if (!(alnum(p[i]) || p[i] == '_' || p[i] == '.' || p[i] == '-')) return false;
  return true;
}

// "<prefix><a>" or "<prefix><a>/<b>": the parts after a fixed prefix, `parts` of them.
static bool parts_after(const char *v, const char *prefix, unsigned parts)
{
  size_t pl = strlen(prefix);
  if (strncmp(v, prefix, pl) || !path_chars(v, 150)) return false;
  const char *p = v + pl;
  for (unsigned i = 0; i < parts; i++) {
    const char *end = strchr(p, '/');
    size_t n = end ? (size_t)(end - p) : strlen(p);
    if (!part_ok(p, n)) return false;
    if (i + 1 < parts) { if (!end) return false; p = end + 1; }
    else if (end) return false;
  }
  return true;
}

static bool charset(const char *v, size_t lo, size_t hi, bool upper, bool first_lower, bool dash, bool dot, bool underscore)
{
  size_t n = strlen(v);
  if (n < lo || n > hi) return false;
  for (size_t i = 0; i < n; i++) {
    char c = v[i];
    bool okc = lower(c) || digit(c) || (upper && c >= 'A' && c <= 'Z') || (dash && c == '-') || (dot && c == '.') || (underscore && c == '_');
    if (!okc || (i == 0 && first_lower && !lower(c))) return false;
  }
  return true;
}

bool br_port_shape_ok(br_port_shape shape, const char *v)
{
  switch (shape) {
  case BR_SHAPE_ANY: return true;
  case BR_SHAPE_ZONE: return charset(v, 2, 32, false, true, true, false, true);
  case BR_SHAPE_SYS_NODE: return !strncmp(v, "/sys/", 5) && path_chars(v, 150) && strlen(v) > 5;
  case BR_SHAPE_SNAKE32: return charset(v, 2, 32, false, true, false, false, true);
  case BR_SHAPE_SNAKE31: return charset(v, 2, 31, false, true, false, false, true);
  case BR_SHAPE_POWER_NODE: return parts_after(v, "/sys/class/power_supply/", 2);
  case BR_SHAPE_INPUT_NAME: return charset(v, 2, 40, true, false, true, true, true);
  case BR_SHAPE_CLASS_DIR: return parts_after(v, "/sys/class/", 1);
  case BR_SHAPE_CLASS_ENTRY: return parts_after(v, "/sys/class/", 2);
  case BR_SHAPE_DEV_NODE: return !strncmp(v, "/dev/", 5) && charset(v + 5, 1, 40, false, false, true, false, true);
  case BR_SHAPE_PREFIX16: return charset(v, 1, 16, false, false, false, false, true);
  case BR_SHAPE_HOST_FILE:
    return (!strncmp(v, "/mnt/", 5) || !strncmp(v, "/vendor/", 8) || !strncmp(v, "/data/", 6) || !strncmp(v, "/sys/", 5)) && path_chars(v, 150);
  case BR_SHAPE_IFNAME: return charset(v, 2, 15, false, true, true, true, true);
  }
  return false;
}

static const char *shape_name(br_port_shape shape)
{
  switch (shape) {
  case BR_SHAPE_ANY: return "a value";
  case BR_SHAPE_ZONE: return "a thermal zone name";
  case BR_SHAPE_SYS_NODE: return "a path under /sys";
  case BR_SHAPE_SNAKE32: case BR_SHAPE_SNAKE31: return "a lowercase name";
  case BR_SHAPE_POWER_NODE: return "a node of /sys/class/power_supply/<supply>/<file>";
  case BR_SHAPE_INPUT_NAME: return "an input device name";
  case BR_SHAPE_CLASS_DIR: return "a folder /sys/class/<name>";
  case BR_SHAPE_CLASS_ENTRY: return "a folder /sys/class/<class>/<name>";
  case BR_SHAPE_DEV_NODE: return "a /dev node";
  case BR_SHAPE_PREFIX16: return "a short lowercase prefix";
  case BR_SHAPE_HOST_FILE: return "a file under /mnt, /vendor, /data or /sys";
  case BR_SHAPE_IFNAME: return "an interface name";
  }
  return "a value";
}

br_port_state br_port_text(const char *key, br_port_shape shape, const char **out)
{
  entry *e = find(key);
  if (!e) return BR_PORT_ABSENT;
  if (!e->value[0]) return BR_PORT_EMPTY;
  if (!br_port_shape_ok(shape, e->value)) return bad(e, shape_name(shape));
  *out = e->value;
  return BR_PORT_SET;
}

const char *br_port_text_or(const char *key, br_port_shape shape, const char *builtin)
{
  const char *v = NULL;
  switch (br_port_text(key, shape, &v)) {
  case BR_PORT_SET: return v;
  case BR_PORT_EMPTY: return "";
  default: return builtin;
  }
}

long br_port_int_or(const char *key, long lo, long hi, long builtin)
{
  long v;
  return br_port_int(key, lo, hi, &v) == BR_PORT_SET ? v : builtin;
}

br_port_state br_port_ints(const char *key, long lo, long hi, unsigned nmin, unsigned nmax, long *out, unsigned *n)
{
  entry *e = find(key);
  char what[96];
  snprintf(what, sizeof what, "%u to %u whole numbers from %ld to %ld", nmin, nmax, lo, hi);
  if (!e) return BR_PORT_ABSENT;
  *n = 0;
  if (!e->value[0]) return BR_PORT_EMPTY;
  long v[BR_PORT_MAX_ITEMS];
  unsigned count = 0;
  const char *p = e->value;
  for (;;) {
    const char *end = strchr(p, ',');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (count == BR_PORT_MAX_ITEMS || count == nmax || !number(p, len, lo, hi, &v[count])) return bad(e, what);
    count++;
    if (!end) break;
    p = end + 1;
  }
  if (count < nmin) return bad(e, what);
  memcpy(out, v, count * sizeof v[0]);
  *n = count;
  return BR_PORT_SET;
}

br_port_state br_port_words(const char *key, br_port_shape shape, unsigned nmax, char items[][BR_PORT_ITEM], unsigned *n)
{
  entry *e = find(key);
  if (!e) return BR_PORT_ABSENT;
  *n = 0;
  if (!e->value[0]) return BR_PORT_EMPTY;
  unsigned count = 0;
  const char *p = e->value;
  for (;;) {
    const char *end = strchr(p, ',');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (count == nmax || count == BR_PORT_MAX_ITEMS || !len || len >= BR_PORT_ITEM) return bad(e, "a list of names");
    memcpy(items[count], p, len);
    items[count][len] = 0;
    if (!br_port_shape_ok(shape, items[count])) return bad(e, shape_name(shape));
    count++;
    if (!end) break;
    p = end + 1;
  }
  *n = count;
  return BR_PORT_SET;
}
