// SPDX-License-Identifier: MIT
// The thermal bridge (thermal.h, README.md): reads the phone's sensors, decides a pressure level, and tells xnuhost
// (its own CPU step and, through hostcap.c, the host's limits) and the guest (drivers/thermal). This file only reads
// (sensors, the override file); hostcap.c is the one writer.
#include "thermal.h"
#include "bridges/bridges.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <time.h>
#include <unistd.h>

// ---- pure ---------------------------------------------------------------------------------------
void br_thermal_limits_default(br_thermal_limits *l)
{
  // The case (Samsung's lrp sensor): its charger already limits current from 37-39 C with the screen on and acts
  // again at 46 C (the phone's device tree, battery,temp_table_LRP_* and battery,mix_v2_lrp_cond 460). Light from
  // 39, serious (HEAVY) from 44, critical (TRAPPING) from 46, SLEEPING from 50: a guess on that scale, not Samsung's
  // own policy, which is not readable (it lived in system_server).
  static const int32_t skin[5] = { 390, 420, 440, 460, 500 };
  memcpy(l->skin, skin, sizeof skin);
  l->skin_hyst = 20;
  l->skin_on_power = 0;
  // The SoC: the X4's first trip is 90 C (cpufreq-cpu7), the GPU's 95 C, the cores pause at 108-110 C (the phone's
  // thermal zones). HEAVY at 95 C, TRAPPING at 105 C: the kernel acts first, iOS is told. Not lower: a boot's first minute
  // reaches 94.6 C on the cores for some seconds (the phone, 2026-11-12), and a step then would only slow the boot.
  l->soc[0] = 950; l->soc[1] = 1050; l->soc_hyst = 50;
  // The cell: charging stops near 50 C on Samsung phones [inference]; HEAVY at 45 C, TRAPPING at 50 C.
  l->battery[0] = 450; l->battery[1] = 500; l->battery_hyst = 20;
  // The steps follow the level (br_thermal_cap_for) and put no ceiling on the clock.
  l->skin_step_from[0] = BR_THERMAL_HEAVY; l->skin_step_from[1] = BR_THERMAL_TRAPPING; l->skin_step_from[2] = BR_THERMAL_SLEEPING;
  for (unsigned k = 0; k < 4; k++) l->step_util[k] = 100;
  l->nheat = 0;
  l->heat_hyst = 5;
}

int br_thermal_heat_parse(const char *text, br_thermal_heat_point *out, unsigned *count)
{
  br_thermal_heat_point v[BR_THERMAL_HEAT_POINTS];
  unsigned n = 0;
  if (!text || !out || !count) return -1;
  const char *p = text;
  for (;;) {
    char *end;
    if (n == BR_THERMAL_HEAT_POINTS) return -1;
    double d = strtod(p, &end);
    if (end == p || d < -50 || d > 200) return -1;
    v[n].from = (int32_t)(d * 10 + (d < 0 ? -0.5 : 0.5));
    p = end;
    long f[3];
    static const long lo[3] = { 10, 0, 0 }, hi[3] = { 100, 31, 100 };
    for (unsigned k = 0; k < 3; k++) {
      while (*p == ' ') p++;
      if (*p++ != ':') return -1;
      f[k] = strtol(p, &end, 10);
      if (end == p || f[k] < lo[k] || f[k] > hi[k]) return -1;
      p = end;
    }
    v[n].clock_pct = (uint8_t)f[0]; v[n].gpu_level = (uint8_t)f[1]; v[n].charge_pct = (uint8_t)f[2];
    if (n && v[n].from <= v[n - 1].from) return -1;         // ascending, or the stairs have no meaning
    n++;
    while (*p == ' ') p++;
    if (*p == ',') { p++; continue; }
    break;
  }
  while (*p == ' ' || *p == '\n') p++;
  if (*p) return -1;
  memcpy(out, v, n * sizeof v[0]);
  *count = n;
  return 0;
}

int br_thermal_limits_parse(const char *text, int32_t *out, unsigned count)
{
  int32_t v[8];
  unsigned n = 0;
  if (!text || count > 8) return -1;
  const char *p = text;
  while (n < count) {
    char *end;
    double d = strtod(p, &end);
    if (end == p || d < -50 || d > 200) return -1;
    v[n++] = (int32_t)(d * 10 + (d < 0 ? -0.5 : 0.5));
    p = end;
    while (*p == ' ') p++;
    if (n < count && *p++ != ',') return -1;
  }
  while (*p == ' ' || *p == '\n') p++;
  if (*p) return -1;
  for (unsigned k = 1; k < count; k++) if (v[k] <= v[k - 1]) return -1;     // ascending, or the hysteresis has no meaning
  memcpy(out, v, count * sizeof v[0]);
  return 0;
}

// The level of one rule: the highest whose threshold the value reaches; a level at or below the previous one is
// kept down to `hyst` below its threshold. A missing reading keeps the previous level.
static unsigned rule(int32_t value, const int32_t *on, const unsigned *levels, unsigned n, unsigned prev, int32_t hyst)
{
  if (value == BR_THERMAL_UNKNOWN) return prev;
  unsigned out = BR_THERMAL_NOMINAL;
  for (unsigned k = 0; k < n; k++)
    if (value >= on[k] - (levels[k] <= prev ? hyst : 0)) out = levels[k];
  return out;
}

// The host limits: the stair of the last point whose `from` the followed temperature reached (none below the first).
static void heat_values(const br_thermal_limits *l, br_thermal_state *s)
{
  s->clock_pct = 100; s->gpu_level = 0; s->charge_pct = 100;
  if (s->heat_temp == BR_THERMAL_UNKNOWN) return;
  for (unsigned k = 0; k < l->nheat && k < BR_THERMAL_HEAT_POINTS; k++)
    if (l->heat[k].from <= s->heat_temp) { s->clock_pct = l->heat[k].clock_pct; s->gpu_level = l->heat[k].gpu_level; s->charge_pct = l->heat[k].charge_pct; }
}

// The temperature the limits follow: heating at once, cooling heat_hyst behind (a limit is eased only when the case is
// that far below the temperature that set it), a missing reading keeps the last.
static void heat_decide(const br_thermal_limits *l, const br_thermal_raw *raw, const br_thermal_state *prev, br_thermal_state *s)
{
  s->heat_temp = BR_THERMAL_UNKNOWN;
  if (l->nheat) {
    const int32_t t = raw->skin, was = prev ? prev->heat_temp : BR_THERMAL_UNKNOWN;
    if (t == BR_THERMAL_UNKNOWN) s->heat_temp = was;
    else if (was == BR_THERMAL_UNKNOWN || t > was) s->heat_temp = t;
    else if (t < was - l->heat_hyst) s->heat_temp = t + l->heat_hyst;
    else s->heat_temp = was;
  }
  heat_values(l, s);
}

void br_thermal_decide(const br_thermal_limits *l, const br_thermal_raw *raw, const br_thermal_state *prev, br_thermal_state *out)
{
  static const unsigned skin_levels[5] = { BR_THERMAL_LIGHT, BR_THERMAL_MODERATE, BR_THERMAL_HEAVY, BR_THERMAL_TRAPPING, BR_THERMAL_SLEEPING };
  static const unsigned two_levels[2] = { BR_THERMAL_HEAVY, BR_THERMAL_TRAPPING };
  br_thermal_state s;
  memset(&s, 0, sizeof s);
  s.raw = *raw;
  int32_t skin_on[5];
  for (unsigned k = 0; k < 5; k++) skin_on[k] = l->skin[k] + (raw->on_power == 1 ? l->skin_on_power : 0);
  s.skin_level = rule(raw->skin, skin_on, skin_levels, 5, prev ? prev->skin_level : 0, l->skin_hyst);
  s.soc_level = rule(raw->soc, l->soc, two_levels, 2, prev ? prev->soc_level : 0, l->soc_hyst);
  s.battery_level = rule(raw->battery, l->battery, two_levels, 2, prev ? prev->battery_level : 0, l->battery_hyst);
  s.level = s.skin_level;
  if (s.soc_level > s.level) s.level = s.soc_level;
  if (s.battery_level > s.level) s.level = s.battery_level;
  if (s.level) {
    if (s.skin_level == s.level) s.reason |= BR_THERMAL_BY_SKIN;
    if (s.soc_level == s.level) s.reason |= BR_THERMAL_BY_SOC;
    if (s.battery_level == s.level) s.reason |= BR_THERMAL_BY_BATTERY;
  }
  unsigned skin_cap = 0;
  for (unsigned k = 0; k < 3; k++) if (s.skin_level >= l->skin_step_from[k]) skin_cap = k + 1;
  s.cap = skin_cap;
  if (br_thermal_cap_for(s.soc_level) > s.cap) s.cap = br_thermal_cap_for(s.soc_level);
  if (br_thermal_cap_for(s.battery_level) > s.cap) s.cap = br_thermal_cap_for(s.battery_level);
  s.util_pct = l->step_util[s.cap];
  heat_decide(l, raw, prev, &s);
  *out = s;
}

unsigned br_thermal_cap_for(unsigned level)
{
  return level >= BR_THERMAL_SLEEPING ? 3 : level >= BR_THERMAL_TRAPPING ? 2 : level >= BR_THERMAL_HEAVY ? 1 : 0;
}

const char *br_thermal_level_name(unsigned level)
{
  switch (level) {
  case BR_THERMAL_NOMINAL: return "nominal";
  case BR_THERMAL_LIGHT: return "light";
  case BR_THERMAL_MODERATE: return "moderate";
  case BR_THERMAL_HEAVY: return "heavy";
  case BR_THERMAL_TRAPPING: return "trapping";
  case BR_THERMAL_SLEEPING: return "sleeping";
  }
  return "?";
}

bool br_thermal_changed(const br_thermal_state *sent, const br_thermal_state *now, uint32_t ms_since_sent)
{
  return sent->level != now->level || sent->cap != now->cap || ms_since_sent >= BR_THERMAL_REPORT_MS;
}

// ---- sysfs --------------------------------------------------------------------------------------
static bool read_line(const char *path, char *out, size_t size)
{
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = read(fd, out, size - 1);
  close(fd);
  if (n <= 0) return false;
  out[n] = 0;
  while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
  return true;
}

static bool read_int(const char *path, long long *out)
{
  char text[32], *end;
  if (!read_line(path, text, sizeof text)) return false;
  errno = 0;
  long long v = strtoll(text, &end, 10);
  if (end == text || errno) return false;
  *out = v;
  return true;
}

// Tenths of a degree from a node in tenths; implausible values (a sensor that is off reads -273 C here) are missing.
static int32_t read_deci(const char *root, const char *rel)
{
  char path[256];
  long long v;
  snprintf(path, sizeof path, "%s%s", root, rel);
  if (!read_int(path, &v) || v < -400 || v > 2000) return BR_THERMAL_UNKNOWN;
  return (int32_t)v;
}

static int group_of(const char *type)
{
  if (!strncmp(type, "cpu-", 4) || !strncmp(type, "cpuss-", 6)) return 0;
  if (!strncmp(type, "gpuss-", 6)) return 1;
  if (!strcmp(type, "ddr")) return 2;
  if (!strcmp(type, "xo-therm")) return 3;
  return -1;
}

int br_thermal_find(const char *root, br_thermal_sensors *s)
{
  memset(s, 0, sizeof *s);
  snprintf(s->root, sizeof s->root, "%.*s", (int)sizeof s->root - 1, root ? root : "");
  char dir[200];
  snprintf(dir, sizeof dir, "%s/sys/class/thermal", s->root);
  DIR *d = opendir(dir);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) && s->nzone < BR_THERMAL_MAX_ZONES) {
      if (strncmp(e->d_name, "thermal_zone", 12) || !isdigit((unsigned char)e->d_name[12])) continue;
      char path[400], type[64];
      snprintf(path, sizeof path, "%s/%.40s/type", dir, e->d_name);
      if (!read_line(path, type, sizeof type)) continue;
      int g = group_of(type);
      if (g < 0) continue;
      br_thermal_zone *z = &s->zone[s->nzone];
      if (snprintf(z->path, sizeof z->path, "%.110s/%.40s/temp", dir, e->d_name) >= (int)sizeof z->path) continue;
      snprintf(z->type, sizeof z->type, "%.*s", (int)sizeof z->type - 1, type);
      z->group = (uint8_t)g;
      s->nzone++;
    }
    closedir(d);
  }
  br_thermal_raw raw;
  br_thermal_read(s, &raw);
  bool any = raw.soc != BR_THERMAL_UNKNOWN || raw.ap != BR_THERMAL_UNKNOWN || raw.battery != BR_THERMAL_UNKNOWN || raw.lrp != BR_THERMAL_UNKNOWN;
  return any ? 0 : -1;
}

void br_thermal_read(const br_thermal_sensors *s, br_thermal_raw *raw)
{
  int32_t best[4] = { BR_THERMAL_UNKNOWN, BR_THERMAL_UNKNOWN, BR_THERMAL_UNKNOWN, BR_THERMAL_UNKNOWN };
  const char *name[4] = { "", "", "", "" };
  for (unsigned i = 0; i < s->nzone; i++) {
    long long v;
    // millidegrees; a zone that is off reads -273000, a broken one huge numbers
    if (!read_int(s->zone[i].path, &v) || v < -40000 || v > 200000) continue;
    int32_t deci = (int32_t)(v / 100);
    unsigned g = s->zone[i].group;
    if (best[g] == BR_THERMAL_UNKNOWN || deci > best[g]) { best[g] = deci; name[g] = s->zone[i].type; }
  }
  memset(raw, 0, sizeof *raw);
  raw->cpu = best[0]; raw->gpu = best[1]; raw->ddr = best[2]; raw->xo = best[3];
  raw->soc = BR_THERMAL_UNKNOWN;
  for (unsigned g = 0; g < 3; g++)
    if (best[g] != BR_THERMAL_UNKNOWN && (raw->soc == BR_THERMAL_UNKNOWN || best[g] > raw->soc)) {
      raw->soc = best[g];
      snprintf(raw->soc_zone, sizeof raw->soc_zone, "%.*s", (int)sizeof raw->soc_zone - 1, name[g]);
    }
  raw->ap = read_deci(s->root, "/sys/class/sec/sec-ap-thermistor/temperature");
  raw->battery = read_deci(s->root, "/sys/class/power_supply/battery/temp");
  raw->lrp = read_deci(s->root, "/sys/class/power_supply/battery/lrp");
  raw->skin = raw->lrp != BR_THERMAL_UNKNOWN ? raw->lrp : raw->ap;
  // On power: a cable or a pad, whether the cell takes current now or not (Full; Not charging when the charger holds back).
  char path[256], status[24];
  snprintf(path, sizeof path, "%s/sys/class/power_supply/battery/status", s->root);
  if (!read_line(path, status, sizeof status)) raw->on_power = -1;
  else if (!strcmp(status, "Discharging")) raw->on_power = 0;
  else if (!strcmp(status, "Charging") || !strcmp(status, "Full") || !strcmp(status, "Not charging")) raw->on_power = 1;
  else raw->on_power = -1;
}

// ---- the session --------------------------------------------------------------------------------
struct br_thermal {
  br_thermal_sensors sensors;
  br_thermal_limits limits;
  uint32_t poll_ms;
  bool cap_off;
  char heat_file[160];
  bool heat_override;                     // the override file applies now, with these three values
  unsigned heat_values[3];
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t wake;
  bool quit;
  br_thermal_fn cap_fn, report_fn;
  void *cap_ctx, *report_ctx;
  br_thermal_state now, sent;
  uint64_t sent_ms;
  br_thermal_state told;                  // what the cap listener last heard (compared: cap, util_pct, clock_pct, gpu_level, charge_pct)
};

static uint64_t now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void deci_text(char *out, size_t size, int32_t v)
{
  if (v == BR_THERMAL_UNKNOWN) snprintf(out, size, "-");
  else snprintf(out, size, "%s%d.%d C", v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
}

static void say_level(const br_thermal_state *s, const br_thermal_state *was)
{
  char skin[16], soc[16], battery[16];
  deci_text(skin, sizeof skin, s->raw.skin);
  deci_text(soc, sizeof soc, s->raw.soc);
  deci_text(battery, sizeof battery, s->raw.battery);
  br_log(1, "thermal: %s (was %s; by%s%s%s): case %s, SoC %s (%s), battery %s%s", br_thermal_level_name(s->level), br_thermal_level_name(was->level),
         s->reason & BR_THERMAL_BY_SKIN ? " case" : "", s->reason & BR_THERMAL_BY_SOC ? " SoC" : "", s->reason & BR_THERMAL_BY_BATTERY ? " battery" : "",
         skin, soc, s->raw.soc_zone[0] ? s->raw.soc_zone : "-", battery, s->raw.on_power == 1 ? ", on power" : "");
}

// ONEIOS_THERMAL_CAP=0: no step, no ceiling, no host limit.
static void no_limits(br_thermal_state *s)
{
  s->cap = 0; s->util_pct = 100;
  s->clock_pct = 100; s->gpu_level = 0; s->charge_pct = 100;
}

// The override file: "CLOCK_PCT GPU_LEVEL CHARGE_PCT". False when it is missing or not that.
static bool read_heat_file(const char *path, unsigned out[3])
{
  char text[64];
  unsigned v[3];
  int used = 0;
  if (!read_line(path, text, sizeof text)) return false;
  if (sscanf(text, "%u %u %u%n", &v[0], &v[1], &v[2], &used) != 3 || used <= 0 || text[used]) return false;
  if (v[0] < 1 || v[0] > 100 || v[1] > 31 || v[2] > 100) return false;
  memcpy(out, v, sizeof v);
  return true;
}

// With the lock held: the file's three values replace the curve's for this poll (heat_temp stays the curve's).
static void heat_override(br_thermal *t, br_thermal_state *next)
{
  unsigned v[3];
  const bool on = read_heat_file(t->heat_file, v);
  if (on) {
    if (!t->heat_override || memcmp(v, t->heat_values, sizeof v))
      br_log(1, "thermal: host limits: %s: CPU clocks %u%%, GPU level %u, charging %u%% (instead of the case temperature's)", t->heat_file, v[0], v[1], v[2]);
    memcpy(t->heat_values, v, sizeof v);
    next->clock_pct = v[0]; next->gpu_level = v[1]; next->charge_pct = v[2];
  } else if (t->heat_override) br_log(1, "thermal: host limits: %s is gone or malformed: the case temperature's again", t->heat_file);
  t->heat_override = on;
}

// With the lock held.
static void step(br_thermal *t)
{
  br_thermal_raw raw;
  br_thermal_read(&t->sensors, &raw);
  br_thermal_state next;
  br_thermal_decide(&t->limits, &raw, &t->now, &next);
  heat_override(t, &next);
  if (t->cap_off) no_limits(&next);
  if (next.level != t->now.level) say_level(&next, &t->now);
  t->now = next;
}

// What a listener that has been told nothing is taken to know: no step, no ceiling, no host limit.
static void none_told(br_thermal_state *s)
{
  memset(s, 0, sizeof *s);
  no_limits(s);
}

static void *worker(void *arg)
{
  br_thermal *t = arg;
  pthread_mutex_lock(&t->lock);
  while (!t->quit) {
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += t->poll_ms / 1000;
    until.tv_nsec += (long)(t->poll_ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&t->wake, &t->lock, &until);
    if (t->quit) break;
    step(t);
    br_thermal_state state = t->now;
    const br_thermal_state *told = &t->told;
    const bool news = told->cap != state.cap || told->util_pct != state.util_pct || told->clock_pct != state.clock_pct ||
                      told->gpu_level != state.gpu_level || told->charge_pct != state.charge_pct;
    br_thermal_fn cap_fn = news ? t->cap_fn : NULL, report_fn = NULL;
    void *cap_ctx = t->cap_ctx, *report_ctx = t->report_ctx;
    if (cap_fn) t->told = state;
    uint64_t now = now_ms();
    if (t->report_fn && br_thermal_changed(&t->sent, &state, (uint32_t)(now - t->sent_ms > UINT32_MAX ? UINT32_MAX : now - t->sent_ms))) {
      report_fn = t->report_fn;
      t->sent = state;
      t->sent_ms = now;
    }
    if (!cap_fn && !report_fn) continue;
    pthread_mutex_unlock(&t->lock);
    if (cap_fn) cap_fn(cap_ctx, &state);
    if (report_fn) report_fn(report_ctx, &state);       // takes the bridge's lock
    pthread_mutex_lock(&t->lock);
  }
  pthread_mutex_unlock(&t->lock);
  return NULL;
}

// The rules by the phone. The defaults above are the S24 Ultra's (SM8650). The S25 Ultra's (SM8750):
// - SoC: its cpu-* zones trip passive at 105 C, then 118 and 120 C, hot at 125 C (read on the phone, 2026-11-13): with
//   the S24's numbers iOS was told "critical" (trapping) at 105 C, before the kernel does anything, and showed "iPhone
//   needs to cool down" during the first boot. There: HEAVY at the first trip, TRAPPING below the second.
// - case: with the S24's 46 C iOS showed "iPhone needs to cool down" on the charger (lrp 46.0-46.4 C) and off it (47.4 C,
//   3.7 A from the cell), while One UI, back on the same phone, showed nothing at lrp 48.5 C on the charger (2026-11-13).
//   There: light 41, moderate 43, heavy 45, trapping 48, sleeping 52 C, each 2 C higher on power.
// - steps: the S25 has no SSRM in a session and step 1 used to be a no-op here (its P cores are one domain), so the
//   case reached 48-52 C before anything acted. The case rule now takes the 4.47 GHz cores away from light (41 C, 43 on
//   power), caps the cores at 70% of their capacity from heavy and 50% from trapping. The SoC and battery rules keep
//   the default mapping: a boot's SoC peak of 103-105 C only gives step 1.
void br_thermal_limits_soc(br_thermal_limits *l, const char *soc)
{
  if (!strcmp(soc, "SM8750")) {
    static const int32_t skin[5] = { 410, 430, 450, 480, 520 };
    memcpy(l->skin, skin, sizeof skin);
    l->skin_on_power = 20;
    l->soc[0] = 1050; l->soc[1] = 1150;
    l->skin_step_from[0] = BR_THERMAL_LIGHT; l->skin_step_from[1] = BR_THERMAL_HEAVY; l->skin_step_from[2] = BR_THERMAL_TRAPPING;
    l->step_util[0] = 100; l->step_util[1] = 100; l->step_util[2] = 70; l->step_util[3] = 50;
    br_log(1, "thermal: rules for %s: SoC heavy from 105 C, trapping from 115 C; case light 41, moderate 43, heavy 45, "
           "trapping 48, sleeping 52 C, 2 C more on power; xnuhost steps from case light, heavy, trapping, at most 70%% "
           "and 50%% of the cores' capacity at steps 2 and 3", soc);
    // The host's own limits by the case temperature (hostcap.c). One UI holds the clusters at 3072000/3840000 kHz and the
    // GPU at thermal_pwrlevel 2-3 at 41.5 C, and at 2400000/2438400 kHz and level 14 at 48 C, siop_level 80 [F, the phone,
    // 2026-11-14]; 87% and 68% of 3532800 kHz are the S25's two caps on its first cluster, the rest continues that line.
    static const br_thermal_heat_point heat[] = {
      { 370, 87, 0, 100 }, { 380, 78, 2, 60 }, { 390, 68, 4, 40 }, { 400, 57, 6, 20 },
      { 410, 51, 7, 10 }, { 420, 44, 8, 0 }, { 430, 39, 9, 0 }, { 440, 33, 10, 0 },
    };
    l->nheat = sizeof heat / sizeof heat[0];
    memcpy(l->heat, heat, sizeof heat);
    l->heat_hyst = 5;
    br_log(1, "thermal: host limits by the case temperature (clock %% of the top, GPU level, charging %%), eased 0.5 C behind: "
           "37 C 87/0/100, 38 C 78/2/60, 39 C 68/4/40, 40 C 57/6/20, 41 C 51/7/10, 42 C 44/8/0, 43 C 39/9/0, 44 C 33/10/0");
  }
}

static void limits_for_soc(br_thermal_limits *l)
{
#ifdef __ANDROID__
  char soc[PROP_VALUE_MAX] = "";
  __system_property_get("ro.soc.model", soc);
  br_thermal_limits_soc(l, soc);
#else
  (void)l;
#endif
}

static void limits_from_env(br_thermal_limits *l)
{
  static const struct { const char *name; size_t offset; unsigned count; } env[] = {
    { "ONEIOS_THERMAL_SKIN", offsetof(br_thermal_limits, skin), 5 },
    { "ONEIOS_THERMAL_SOC", offsetof(br_thermal_limits, soc), 2 },
    { "ONEIOS_THERMAL_BATTERY", offsetof(br_thermal_limits, battery), 2 },
    { "ASOFT_THERMAL_SKIN_ON_POWER", offsetof(br_thermal_limits, skin_on_power), 1 },
  };
  for (unsigned i = 0; i < sizeof env / sizeof env[0]; i++) {
    const char *text = getenv(env[i].name);
    if (!text) continue;
    if (br_thermal_limits_parse(text, (int32_t *)((char *)l + env[i].offset), env[i].count))
      br_log(0, "thermal: %s=\"%s\" is not %u ascending degrees (\"39,42,44,46,50\"): the defaults stay", env[i].name, text, env[i].count);
  }
  const char *heat = getenv("ASOFT_THERMAL_HEAT");
  if (heat) {
    br_thermal_heat_point points[BR_THERMAL_HEAT_POINTS];
    unsigned n;
    if (!strcmp(heat, "0") || !strcmp(heat, "off")) l->nheat = 0;
    else if (br_thermal_heat_parse(heat, points, &n)) br_log(0, "thermal: ASOFT_THERMAL_HEAT=\"%s\" is not 0, off or ascending \"degrees:clock%%:gpu level:charging%%\" "
                                                              "(\"37:87:0:100,38:78:2:60\", at most %u): the phone's table stays", heat, BR_THERMAL_HEAT_POINTS);
    else { memcpy(l->heat, points, n * sizeof points[0]); l->nheat = n; }
  }
}

void br_thermal_limits_phone(br_thermal_limits *l)
{
  br_thermal_limits_default(l);
  limits_for_soc(l);
  limits_from_env(l);
}

br_thermal *br_thermal_open(const br_thermal_options *options)
{
  br_thermal *t = calloc(1, sizeof *t);
  if (!t) return NULL;
  if (br_thermal_find(options ? options->root : NULL, &t->sensors)) {
    br_log(1, "thermal: off: no thermal zone, board thermistor or battery temperature can be read");
    free(t);
    return NULL;
  }
  if (options && options->limits) t->limits = *options->limits;
  else if (options) br_thermal_limits_default(&t->limits);
  else br_thermal_limits_phone(&t->limits);
  const char *cap = getenv("ONEIOS_THERMAL_CAP");
  t->cap_off = cap && !strcmp(cap, "0");
  const char *heat_file = options && options->heat_file ? options->heat_file : getenv("ASOFT_THERMAL_HEAT_FILE");
  snprintf(t->heat_file, sizeof t->heat_file, "%s", heat_file && *heat_file ? heat_file : "/data/session/heat-override");
  t->poll_ms = options && options->poll_ms ? options->poll_ms : BR_THERMAL_POLL_MS;
  br_thermal_raw raw;
  br_thermal_read(&t->sensors, &raw);
  br_thermal_decide(&t->limits, &raw, NULL, &t->now);
  if (t->cap_off) no_limits(&t->now);
  none_told(&t->told);
  t->sent = t->now;
  t->sent_ms = now_ms();
  pthread_mutex_init(&t->lock, NULL);
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&t->wake, &attr);
  pthread_condattr_destroy(&attr);
  if (pthread_create(&t->thread, NULL, worker, t)) {
    br_log(0, "thermal: off: no thread");
    pthread_cond_destroy(&t->wake);
    pthread_mutex_destroy(&t->lock);
    free(t);
    return NULL;
  }
  char skin[16], soc[16], battery[16];
  deci_text(skin, sizeof skin, raw.skin);
  deci_text(soc, sizeof soc, raw.soc);
  deci_text(battery, sizeof battery, raw.battery);
  br_log(1, "thermal: on: %u zones; case %s (%s), SoC %s (%s), battery %s%s; %s; read every %u ms%s", t->sensors.nzone, skin,
         raw.lrp != BR_THERMAL_UNKNOWN ? "lrp" : "ap thermistor", soc, raw.soc_zone[0] ? raw.soc_zone : "-", battery,
         raw.on_power == 1 ? ", on power" : raw.on_power == 0 ? ", on the battery" : "",
         br_thermal_level_name(t->now.level), t->poll_ms, t->cap_off ? "; ONEIOS_THERMAL_CAP=0: xnuhost does not hold itself back" : "");
  return t;
}

void br_thermal_get(br_thermal *t, br_thermal_state *out)
{
  pthread_mutex_lock(&t->lock);
  *out = t->now;
  pthread_mutex_unlock(&t->lock);
}

void br_thermal_on_cap(br_thermal *t, br_thermal_fn fn, void *ctx)
{
  pthread_mutex_lock(&t->lock);
  t->cap_fn = fn;
  t->cap_ctx = ctx;
  none_told(&t->told);                      // a new listener hears the current state at the next read unless it is "no limit"
  pthread_cond_broadcast(&t->wake);
  pthread_mutex_unlock(&t->lock);
}

void br_thermal_on_report(br_thermal *t, br_thermal_fn fn, void *ctx)
{
  pthread_mutex_lock(&t->lock);
  t->report_fn = fn;
  t->report_ctx = ctx;
  t->sent = t->now;                         // the caller sends the current state itself (br_thermal_get)
  t->sent_ms = now_ms();
  pthread_mutex_unlock(&t->lock);
}

void br_thermal_close(br_thermal *t)
{
  pthread_mutex_lock(&t->lock);
  t->quit = true;
  pthread_cond_broadcast(&t->wake);
  pthread_mutex_unlock(&t->lock);
  pthread_join(t->thread, NULL);
  pthread_cond_destroy(&t->wake);
  pthread_mutex_destroy(&t->lock);
  free(t);
}
