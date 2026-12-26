// SPDX-License-Identifier: MIT
// Host tests of the thermal bridge: the limits parser, the rules and their hysteresis, the step's CPUs on the S24
// Ultra's and S25 Ultra's topologies, the steps' ceilings, the sysfs reader on a fake tree, the worker's two listeners,
// the host limits' curve, parser and override file, and hostcap.c on a fake sysfs.
#include "thermal.h"
#include "bridges/bridges.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int checks, failed;
#define CHECK(cond) do { checks++; if (!(cond)) { failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static char base[256];

static void put(const char *rel, const char *text)
{
  char path[512], dir[512];
  snprintf(path, sizeof path, "%s%s", base, rel);
  snprintf(dir, sizeof dir, "%s", path);
  for (char *p = dir + strlen(base) + 1; *p; p++)
    if (*p == '/') { *p = 0; mkdir(dir, 0755); *p = '/'; }
  FILE *f = fopen(path, "w");
  if (!f) { perror(path); exit(1); }
  fputs(text, f);
  fclose(f);
}

static void zone(unsigned n, const char *type, long milli)
{
  char rel[128], text[32];
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/type", n);
  snprintf(text, sizeof text, "%s\n", type);
  put(rel, text);
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/temp", n);
  snprintf(text, sizeof text, "%ld\n", milli);
  put(rel, text);
}

static br_thermal_raw raw_with(int32_t skin, int32_t soc, int32_t battery)
{
  br_thermal_raw r;
  memset(&r, 0, sizeof r);
  r.cpu = r.gpu = r.ddr = r.xo = r.ap = r.lrp = BR_THERMAL_UNKNOWN;
  r.skin = skin; r.soc = soc; r.battery = battery;
  return r;
}

static void test_parse(void)
{
  int32_t v[5] = { 0 };
  CHECK(br_thermal_limits_parse("39,42,44,46,50", v, 5) == 0 && v[0] == 390 && v[4] == 500);
  CHECK(br_thermal_limits_parse("38.5, 41,43,45,49\n", v, 5) == 0 && v[0] == 385 && v[1] == 410);
  CHECK(br_thermal_limits_parse("44,42,46,48,50", v, 5) == -1 && v[0] == 385);       // not ascending: unchanged
  CHECK(br_thermal_limits_parse("39,42", v, 5) == -1);
  CHECK(br_thermal_limits_parse("90,100,110", v, 2) == -1);
  CHECK(br_thermal_limits_parse("x", v, 2) == -1);
  int32_t w[2];
  CHECK(br_thermal_limits_parse("90,100", w, 2) == 0 && w[0] == 900 && w[1] == 1000);
}

static void test_rules(void)
{
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  br_thermal_state s, prev;
  br_thermal_raw r = raw_with(300, 500, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_NOMINAL && s.cap == 0 && s.reason == 0);
  r = raw_with(395, 500, 300);
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_LIGHT && prev.reason == BR_THERMAL_BY_SKIN && prev.cap == 0);
  r = raw_with(445, 500, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.cap == 1);
  // hysteresis: 43.0 C keeps HEAVY (on at 44, off below 42), 41.9 C drops to MODERATE (whose own threshold is 42, held to 40)
  r = raw_with(430, 500, 300);
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_HEAVY);
  r = raw_with(419, 500, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_MODERATE && s.cap == 0);
  // rising again needs the full threshold: 43.9 C is not HEAVY from MODERATE
  r = raw_with(439, 500, 300);
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_MODERATE);
  // the SoC rule alone
  r = raw_with(350, 955, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.reason == BR_THERMAL_BY_SOC && s.skin_level == BR_THERMAL_NOMINAL);
  r = raw_with(350, 1055, 300);
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_TRAPPING && prev.cap == 2);
  r = raw_with(350, 1010, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_TRAPPING);                   // held to 100 C
  r = raw_with(350, 990, 300);
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_HEAVY);                   // below 100, above 90
  // two rules at one level: both named
  r = raw_with(445, 950, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.reason == (BR_THERMAL_BY_SKIN | BR_THERMAL_BY_SOC));
  // the battery
  r = raw_with(350, 500, 505);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_TRAPPING && s.reason == BR_THERMAL_BY_BATTERY);
  // a missing reading keeps its rule's level
  r = raw_with(BR_THERMAL_UNKNOWN, BR_THERMAL_UNKNOWN, 300);
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.skin_level == prev.skin_level && s.soc_level == prev.soc_level);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_NOMINAL);
  // sleeping, and the steps
  r = raw_with(505, 500, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_SLEEPING && s.cap == 3);
  CHECK(br_thermal_cap_for(BR_THERMAL_MODERATE) == 0 && br_thermal_cap_for(BR_THERMAL_HEAVY) == 1 && br_thermal_cap_for(BR_THERMAL_TRAPPING) == 2);
  CHECK(!strcmp(br_thermal_level_name(BR_THERMAL_TRAPPING), "trapping") && !strcmp(br_thermal_level_name(7), "?"));
  // what is worth a message
  br_thermal_state a = s, b = s;
  CHECK(!br_thermal_changed(&a, &b, 1000));
  CHECK(br_thermal_changed(&a, &b, BR_THERMAL_REPORT_MS));
  b.level = BR_THERMAL_HEAVY;
  CHECK(br_thermal_changed(&a, &b, 0));
}

// The S24 Ultra: cpu0-1 A520 (policy0, 2.27 GHz), cpu2-4 A720 (policy2, 3.15), cpu5-6 A720 (policy5, 2.96), cpu7 X4 (policy7, 3.40).
static void s24_topology(br_cpu_topology *t)
{
  memset(t, 0, sizeof *t);
  static const unsigned policy[8] = { 0, 0, 2, 2, 2, 5, 5, 7 }, cap[8] = { 325, 325, 870, 870, 870, 870, 870, 1024 };
  static const uint32_t khz[8] = { 2265600, 2265600, 3148800, 3148800, 3148800, 2956800, 2956800, 3398400 };
  t->ncpu = 8;
  for (unsigned i = 0; i < 8; i++) {
    t->cpu[i].present = true; t->cpu[i].policy = policy[i]; t->cpu[i].capacity = cap[i]; t->cpu[i].max_khz = khz[i];
    t->cpu[i].type = i < 2 ? 'E' : 'P';
  }
  t->n_e = 2; t->n_p = 6;
}

static void test_masks(void)
{
  br_cpu_topology t;
  s24_topology(&t);
  CHECK(br_cpu_thermal_mask(&t, 'P', 0) == 0xfc && br_cpu_thermal_mask(&t, 'E', 0) == 0x03);
  CHECK(br_cpu_thermal_mask(&t, 'P', 1) == 0x7c);          // without the X4
  CHECK(br_cpu_thermal_mask(&t, 'P', 2) == 0x63);          // cpu5-6 (the slowest top clock) and the E cores
  CHECK(br_cpu_thermal_mask(&t, 'P', 3) == 0x03);
  CHECK(br_cpu_thermal_mask(&t, 'E', 3) == 0x03);
  br_cpu_plan base, plan;
  CHECK(br_cpu_plan_make(&t, 8, false, &base) == 0);
  plan = base;
  br_cpu_plan_cap(&plan, &base, &t, 1);
  CHECK(plan.v[0].affinity == 0x03 && plan.v[2].affinity == 0x7c && plan.v[7].affinity == 0x7c);
  // step 2: the P vCPUs on cpu5-6 and the E cores (they lost the E cores before 2026-11-13: 0x60), the E vCPUs on theirs
  br_cpu_plan_cap(&plan, &base, &t, 2);
  CHECK(plan.v[0].affinity == 0x03 && plan.v[1].affinity == 0x03 && plan.v[2].affinity == 0x63 && plan.v[7].affinity == 0x63);
  br_cpu_plan_cap(&plan, &base, &t, 3);
  CHECK(plan.v[0].affinity == 0x03 && plan.v[7].affinity == 0x03);
  // cpu-pin: one core each while the kind's vCPUs fit the mask, else the whole mask (never three to a core)
  br_cpu_plan_cap(&plan, &base, &t, 0);
  CHECK(plan.v[7].affinity == 0xfc);
  CHECK(br_cpu_pin_mask(&plan, &base, 0) == 0x01 && br_cpu_pin_mask(&plan, &base, 1) == 0x02);
  CHECK(br_cpu_pin_mask(&plan, &base, 2) == 0x04 && br_cpu_pin_mask(&plan, &base, 7) == 0x80);
  uint64_t seen = 0;
  for (unsigned i = 2; i < 8; i++) seen |= br_cpu_pin_mask(&plan, &base, i);
  CHECK(seen == 0xfc);                                      // six P vCPUs, six P cores, each its own
  br_cpu_plan_cap(&plan, &base, &t, 1);                       // five P cores for six P vCPUs
  CHECK(br_cpu_pin_mask(&plan, &base, 2) == 0x7c && br_cpu_pin_mask(&plan, &base, 0) == 0x01);
  br_cpu_plan_cap(&plan, &base, &t, 2);
  CHECK(br_cpu_pin_mask(&plan, &base, 7) == 0x63 && br_cpu_pin_mask(&plan, &base, 1) == 0x02);
  CHECK(br_cpu_pin_mask(&plan, &base, 8) == 0);
  br_cpu_plan_cap(&plan, &base, &t, 0);
  // pinned: each vCPU's own core when the step allows it, the step's CPUs when it does not
  CHECK(br_cpu_plan_make(&t, 8, true, &base) == 0);
  plan = base;
  br_cpu_plan_cap(&plan, &base, &t, 1);
  CHECK(base.v[2].affinity == 0x80 && plan.v[2].affinity == 0x7c);       // the X4's vCPU moves to the other P cores
  CHECK(plan.v[3].affinity == base.v[3].affinity);
  // one kind of core: the steps still leave CPUs
  br_cpu_topology same;
  memset(&same, 0, sizeof same);
  same.ncpu = 4;
  for (unsigned i = 0; i < 4; i++) { same.cpu[i].present = true; same.cpu[i].policy = 0; same.cpu[i].max_khz = 2000000; same.cpu[i].type = 'P'; }
  same.n_p = 4;
  CHECK(br_cpu_thermal_mask(&same, 'P', 1) == 0x0f && br_cpu_thermal_mask(&same, 'P', 3) == 0x0f);
}

// The S25 Ultra: cpu0-5 policy0 (3.53 GHz, capacity 765, "E" for the lowest capacity), cpu6-7 policy6 (4.47 GHz, 1024, "P").
static void s25_topology(br_cpu_topology *t)
{
  memset(t, 0, sizeof *t);
  t->ncpu = 8;
  for (unsigned i = 0; i < 8; i++) {
    const bool p = i >= 6;
    t->cpu[i].present = true; t->cpu[i].policy = p ? 6 : 0; t->cpu[i].capacity = p ? 1024 : 765;
    t->cpu[i].max_khz = p ? 4473600 : 3532800; t->cpu[i].type = p ? 'P' : 'E';
  }
  t->n_e = 6; t->n_p = 2;
}

// One P domain: step 1 moves the P vCPUs to the E cores (it was a no-op), and a P vCPU there is not pinned by rank.
static void test_s25(void)
{
  br_cpu_topology t;
  s25_topology(&t);
  CHECK(br_cpu_thermal_mask(&t, 'P', 0) == 0xc0);
  for (unsigned cap = 1; cap <= 3; cap++) CHECK(br_cpu_thermal_mask(&t, 'P', cap) == 0x3f);
  for (unsigned cap = 0; cap <= 3; cap++) CHECK(br_cpu_thermal_mask(&t, 'E', cap) == 0x3f);
  br_cpu_plan base, plan;
  CHECK(br_cpu_plan_make(&t, 8, true, &base) == 0);
  CHECK(base.v[6].affinity == 0x40 && base.v[7].affinity == 0x80);
  plan = base;
  br_cpu_plan_cap(&plan, &base, &t, 1);
  CHECK(plan.v[6].affinity == 0x3f && plan.v[7].affinity == 0x3f);
  CHECK(br_cpu_pin_mask(&plan, &base, 6) == 0x3f && br_cpu_pin_mask(&plan, &base, 7) == 0x3f);
  CHECK(br_cpu_pin_mask(&plan, &base, 0) == 0x01 && br_cpu_pin_mask(&plan, &base, 5) == 0x20);
  br_cpu_plan_cap(&plan, &base, &t, 0);
  CHECK(br_cpu_pin_mask(&plan, &base, 6) == 0x40 && br_cpu_pin_mask(&plan, &base, 7) == 0x80);
}

// The ceiling: a percentage of the fastest CPU of the mask's capacity.
static void test_util(void)
{
  br_cpu_topology t;
  s25_topology(&t);
  CHECK(br_cpu_util_ceiling(&t, 0x3f, 70) == 535 && br_cpu_util_ceiling(&t, 0x3f, 50) == 382);
  CHECK(br_cpu_util_ceiling(&t, 0x3f, 100) == 1024 && br_cpu_util_ceiling(&t, 0, 50) == 1024);
  CHECK(br_cpu_util_ceiling(&t, 0xff, 50) == 512);          // the 4.47 GHz cores set it
  br_cpu_topology plain;
  memset(&plain, 0, sizeof plain);
  plain.ncpu = 4;
  for (unsigned i = 0; i < 4; i++) plain.cpu[i].present = true;
  CHECK(br_cpu_util_ceiling(&plain, 0x0f, 70) == 1024 * 70 / 100);   // no capacity reported
  // the syscall: WSL's kernel may lack uclamp, so only that it answers
  const int rc = br_cpu_util_max(0, 1024);
  CHECK(rc == 0 || rc < 0);
}

// The steps by the case rule with the S25's limits, and the defaults' behaviour unchanged.
static void test_steps(void)
{
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  for (unsigned k = 0; k < 4; k++) CHECK(l.step_util[k] == 100);
  br_thermal_state s;
  for (int32_t skin = 300; skin <= 560; skin += 5)
    for (int32_t soc = 500; soc <= 1100; soc += 50) {
      br_thermal_raw r = raw_with(skin, soc, 300);
      br_thermal_decide(&l, &r, NULL, &s);
      CHECK(s.util_pct == 100 && s.cap == br_thermal_cap_for(s.level));
    }
  const int32_t skin[5] = { 410, 430, 450, 480, 520 };
  memcpy(l.skin, skin, sizeof skin);
  l.skin_on_power = 20;
  l.soc[0] = 1050; l.soc[1] = 1150;
  l.skin_step_from[0] = BR_THERMAL_LIGHT; l.skin_step_from[1] = BR_THERMAL_HEAVY; l.skin_step_from[2] = BR_THERMAL_TRAPPING;
  l.step_util[0] = 100; l.step_util[1] = 100; l.step_util[2] = 70; l.step_util[3] = 50;
  br_thermal_raw r = raw_with(415, 500, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_LIGHT && s.cap == 1 && s.util_pct == 100);
  r = raw_with(455, 500, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.cap == 2 && s.util_pct == 70);
  r = raw_with(485, 500, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.cap == 3 && s.util_pct == 50);
  r = raw_with(420, 500, 300);
  r.on_power = 1;
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_NOMINAL && s.cap == 0 && s.util_pct == 100);
  r = raw_with(300, 1060, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.reason == BR_THERMAL_BY_SOC && s.cap == 1 && s.util_pct == 100);
}

// The case rule on power: every threshold skin_on_power higher (the S25 Ultra's 2 C); off power and unknown as before.
static void test_on_power(void)
{
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  CHECK(l.skin_on_power == 0);
  l.skin_on_power = 20;
  br_thermal_state s, prev;
  br_thermal_raw r = raw_with(465, 500, 300);
  r.on_power = 1;
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.skin_level == BR_THERMAL_HEAVY);    // 46.5 C on power: trapping only from 48
  r.on_power = 0;
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_TRAPPING && prev.reason == BR_THERMAL_BY_SKIN);   // the cable out: 46 C again
  r.on_power = -1;
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_TRAPPING);                                      // unknown: no allowance
  r = raw_with(475, 500, 300);
  r.on_power = 1;
  br_thermal_decide(&l, &r, &prev, &s);
  CHECK(s.level == BR_THERMAL_TRAPPING);                                      // held: on at 48, off below 46
  r.skin = 459;
  br_thermal_decide(&l, &r, &s, &prev);
  CHECK(prev.level == BR_THERMAL_HEAVY);
  int32_t v[1];
  CHECK(br_thermal_limits_parse("2", v, 1) == 0 && v[0] == 20);
}

static void test_sysfs(void)
{
  zone(0, "aoss-0", 30000);
  zone(1, "cpu-1-2-1", 61500);
  zone(2, "cpuss-0", 40000);
  zone(3, "gpuss-0", 55000);
  zone(4, "ddr", 45000);
  zone(5, "xo-therm", 33204);
  zone(6, "epm0", -273000);
  zone(7, "cpu-0-0-0", -273000);            // an off sensor is not the hottest
  put("/sys/class/sec/sec-ap-thermistor/temperature", "362\n");
  put("/sys/class/power_supply/battery/temp", "331\n");
  br_thermal_sensors s;
  CHECK(br_thermal_find(base, &s) == 0);
  CHECK(s.nzone == 6);
  br_thermal_raw r;
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 615 && r.gpu == 550 && r.ddr == 450 && r.xo == 332 && r.soc == 615 && !strcmp(r.soc_zone, "cpu-1-2-1"));
  CHECK(r.ap == 362 && r.battery == 331 && r.lrp == BR_THERMAL_UNKNOWN && r.skin == 362);      // no lrp: the board thermistor
  put("/sys/class/power_supply/battery/lrp", "401\n");
  br_thermal_read(&s, &r);
  CHECK(r.lrp == 401 && r.skin == 401);
  CHECK(r.on_power == -1);                  // no status node
  static const struct { const char *status; int on; } power[] = {
    { "Charging\n", 1 }, { "Full\n", 1 }, { "Not charging\n", 1 }, { "Discharging\n", 0 }, { "Unknown\n", -1 },
  };
  for (unsigned i = 0; i < sizeof power / sizeof power[0]; i++) {
    put("/sys/class/power_supply/battery/status", power[i].status);
    br_thermal_read(&s, &r);
    CHECK(r.on_power == power[i].on);
  }
  zone(3, "gpuss-0", 71000);
  br_thermal_read(&s, &r);
  CHECK(r.soc == 710 && !strcmp(r.soc_zone, "gpuss-0"));
  // nothing at all
  char empty[300];
  snprintf(empty, sizeof empty, "%s/none", base);
  mkdir(empty, 0755);
  CHECK(br_thermal_find(empty, &s) == -1);
}

static struct { int caps, reports; unsigned last_cap, last_level, last_clock; } seen;
static void on_cap(void *ctx, const br_thermal_state *st) { (void)ctx; __atomic_fetch_add(&seen.caps, 1, __ATOMIC_RELAXED); seen.last_cap = st->cap; seen.last_clock = st->clock_pct; }
static void on_report(void *ctx, const br_thermal_state *st) { (void)ctx; __atomic_fetch_add(&seen.reports, 1, __ATOMIC_RELAXED); seen.last_level = st->level; }

static void wait_ms(unsigned ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&t, NULL); }

static void test_worker(void)
{
  put("/sys/class/power_supply/battery/lrp", "350\n");
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  br_thermal_options o = { .root = base, .poll_ms = 20, .limits = &l };
  br_thermal *t = br_thermal_open(&o);
  CHECK(t != NULL);
  if (!t) return;
  br_thermal_state st;
  br_thermal_get(t, &st);
  CHECK(st.level == BR_THERMAL_NOMINAL && st.raw.skin == 350);
  br_thermal_on_cap(t, on_cap, NULL);
  br_thermal_on_report(t, on_report, NULL);
  wait_ms(150);
  CHECK(seen.caps == 0 && seen.reports == 0);            // nothing changed: no message before BR_THERMAL_REPORT_MS
  put("/sys/class/power_supply/battery/lrp", "447\n");
  wait_ms(200);
  CHECK(seen.caps == 1 && seen.last_cap == 1);
  CHECK(seen.reports == 1 && seen.last_level == BR_THERMAL_HEAVY);
  put("/sys/class/power_supply/battery/lrp", "462\n");
  wait_ms(200);
  CHECK(seen.caps == 2 && seen.last_cap == 2 && seen.last_level == BR_THERMAL_TRAPPING);
  put("/sys/class/power_supply/battery/lrp", "300\n");
  wait_ms(200);
  CHECK(seen.caps == 3 && seen.last_cap == 0 && seen.last_level == BR_THERMAL_NOMINAL);
  br_thermal_on_cap(t, NULL, NULL);
  br_thermal_on_report(t, NULL, NULL);
  put("/sys/class/power_supply/battery/lrp", "470\n");
  wait_ms(150);
  CHECK(seen.caps == 3 && seen.reports == 3);
  br_thermal_get(t, &st);
  CHECK(st.level == BR_THERMAL_TRAPPING);                 // still read with no listener: the next listener hears it
  br_thermal_on_cap(t, on_cap, NULL);
  wait_ms(150);
  CHECK(seen.caps == 4 && seen.last_cap == 2);
  br_thermal_close(t);
}

// ---- the host limits ----------------------------------------------------------------------------
static br_thermal_limits sm8750(void)
{
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  br_thermal_limits_soc(&l, "SM8750");
  return l;
}

static br_thermal_state decide_at(const br_thermal_limits *l, int32_t skin, const br_thermal_state *prev)
{
  br_thermal_state s;
  br_thermal_raw r = raw_with(skin, 500, 300);
  br_thermal_decide(l, &r, prev, &s);
  return s;
}

#define LIMITS_ARE(st, c, g, p) ((st).clock_pct == (c) && (st).gpu_level == (g) && (st).charge_pct == (p))

static void test_heat_curve(void)
{
  br_thermal_limits plain;
  br_thermal_limits_default(&plain);
  CHECK(plain.nheat == 0 && plain.heat_hyst == 5);
  br_thermal_state s = decide_at(&plain, 450, NULL);
  CHECK(s.heat_temp == BR_THERMAL_UNKNOWN && LIMITS_ARE(s, 100, 0, 100));
  br_thermal_limits_soc(&plain, "SM8650");
  CHECK(plain.nheat == 0);
  const br_thermal_limits l = sm8750();
  CHECK(l.nheat == 8 && l.heat_hyst == 5 && l.heat[0].from == 370 && l.heat[7].from == 440 && l.skin[0] == 410 && l.step_util[3] == 50);
  // each stair, from nothing
  static const struct { int32_t t; unsigned clock, gpu, charge; } stairs[] = {
    { 300, 100, 0, 100 }, { 369, 100, 0, 100 }, { 370, 87, 0, 100 }, { 379, 87, 0, 100 }, { 380, 78, 2, 60 }, { 390, 68, 4, 40 },
    { 400, 57, 6, 20 }, { 410, 51, 7, 10 }, { 420, 44, 8, 0 }, { 430, 39, 9, 0 }, { 440, 33, 10, 0 }, { 520, 33, 10, 0 },
  };
  for (unsigned i = 0; i < sizeof stairs / sizeof stairs[0]; i++) {
    s = decide_at(&l, stairs[i].t, NULL);
    CHECK(s.heat_temp == stairs[i].t && LIMITS_ARE(s, stairs[i].clock, stairs[i].gpu, stairs[i].charge));
  }
  // heating is followed at once, cooling 0.5 C behind: 42.1 C is held down to 41.6 C, 41.5 C is followed as 42.0 C, 41.4 C as 41.9 C
  s = decide_at(&l, 360, NULL);
  s = decide_at(&l, 421, &s);
  CHECK(s.heat_temp == 421 && LIMITS_ARE(s, 44, 8, 0));
  s = decide_at(&l, 420, &s);
  CHECK(s.heat_temp == 421 && LIMITS_ARE(s, 44, 8, 0));
  s = decide_at(&l, 416, &s);
  CHECK(s.heat_temp == 421 && LIMITS_ARE(s, 44, 8, 0));
  s = decide_at(&l, 415, &s);
  CHECK(s.heat_temp == 420 && LIMITS_ARE(s, 44, 8, 0));                   // below 421 - 5: followed 5 behind
  s = decide_at(&l, 414, &s);
  CHECK(s.heat_temp == 419 && LIMITS_ARE(s, 51, 7, 10));
  s = decide_at(&l, 390, &s);
  CHECK(s.heat_temp == 395 && LIMITS_ARE(s, 68, 4, 40));
  s = decide_at(&l, 392, &s);
  CHECK(s.heat_temp == 395);                                              // inside the band: held
  s = decide_at(&l, 396, &s);
  CHECK(s.heat_temp == 396);                                              // heating: at once
  s = decide_at(&l, 300, &s);
  CHECK(s.heat_temp == 305 && LIMITS_ARE(s, 100, 0, 100));
  // an unknown temperature keeps the last one and its limits; with nothing before it there are none
  s = decide_at(&l, 430, NULL);
  const br_thermal_state warm = s;
  s = decide_at(&l, BR_THERMAL_UNKNOWN, &warm);
  CHECK(s.heat_temp == 430 && LIMITS_ARE(s, 39, 9, 0));
  s = decide_at(&l, BR_THERMAL_UNKNOWN, NULL);
  CHECK(s.heat_temp == BR_THERMAL_UNKNOWN && LIMITS_ARE(s, 100, 0, 100));
  // a table of its own and its own hysteresis
  br_thermal_limits m = l;
  m.nheat = 2; m.heat_hyst = 20;
  m.heat[0] = (br_thermal_heat_point){ 300, 90, 1, 90 };
  m.heat[1] = (br_thermal_heat_point){ 350, 50, 5, 20 };
  s = decide_at(&m, 355, NULL);
  s = decide_at(&m, 340, &s);
  CHECK(s.heat_temp == 355 && LIMITS_ARE(s, 50, 5, 20));
  s = decide_at(&m, 330, &s);
  CHECK(s.heat_temp == 350 && LIMITS_ARE(s, 50, 5, 20));
  s = decide_at(&m, 320, &s);
  CHECK(s.heat_temp == 340 && LIMITS_ARE(s, 90, 1, 90));
  // the other rules and the steps are not touched by the table
  s = decide_at(&l, 485, NULL);
  CHECK(s.cap == 3 && s.util_pct == 50 && LIMITS_ARE(s, 33, 10, 0));
}

static void test_heat_parse(void)
{
  br_thermal_heat_point p[BR_THERMAL_HEAT_POINTS];
  unsigned n = 99;
  CHECK(br_thermal_heat_parse("37:87:0:100,38:78:2:60,39.5:68:4:40", p, &n) == 0 && n == 3);
  CHECK(p[0].from == 370 && p[0].clock_pct == 87 && p[0].gpu_level == 0 && p[0].charge_pct == 100);
  CHECK(p[2].from == 395 && p[2].clock_pct == 68 && p[2].gpu_level == 4 && p[2].charge_pct == 40);
  CHECK(br_thermal_heat_parse(" 40 : 10 : 31 : 0 , 41:100:0:100\n", p, &n) == 0 && n == 2 && p[0].from == 400 && p[0].clock_pct == 10 && p[0].gpu_level == 31);
  n = 7;
  p[0].from = 1234;
  CHECK(br_thermal_heat_parse("37:87:0", p, &n) == -1 && n == 7 && p[0].from == 1234);          // unchanged on a failure
  CHECK(br_thermal_heat_parse("", p, &n) == -1);
  CHECK(br_thermal_heat_parse("x", p, &n) == -1);
  CHECK(br_thermal_heat_parse("37:87:0:100,", p, &n) == -1);
  CHECK(br_thermal_heat_parse("37:87:0:100 junk", p, &n) == -1);
  CHECK(br_thermal_heat_parse("37:9:0:100", p, &n) == -1);                                        // clock 10..100
  CHECK(br_thermal_heat_parse("37:101:0:100", p, &n) == -1);
  CHECK(br_thermal_heat_parse("37:87:32:100", p, &n) == -1);                                      // GPU level 0..31
  CHECK(br_thermal_heat_parse("37:87:0:101", p, &n) == -1);                                       // charging 0..100
  CHECK(br_thermal_heat_parse("37:87:0:-1", p, &n) == -1);
  CHECK(br_thermal_heat_parse("38:87:0:100,37:78:2:60", p, &n) == -1);                            // not ascending
  CHECK(br_thermal_heat_parse("38:87:0:100,38:78:2:60", p, &n) == -1);
  CHECK(br_thermal_heat_parse("999:87:0:100", p, &n) == -1);
  CHECK(br_thermal_heat_parse(NULL, p, &n) == -1);
  char text[256];
  for (unsigned count = BR_THERMAL_HEAT_POINTS; count <= BR_THERMAL_HEAT_POINTS + 1; count++) {
    size_t used = 0;
    text[0] = 0;
    for (unsigned k = 0; k < count; k++) used += (size_t)snprintf(text + used, sizeof text - used, "%s%u:80:1:50", k ? "," : "", 30 + k);
    CHECK(br_thermal_heat_parse(text, p, &n) == (count == BR_THERMAL_HEAT_POINTS ? 0 : -1));     // at most 12
  }
  CHECK(n == BR_THERMAL_HEAT_POINTS && p[11].from == 410);
}

static struct { int lines; char last[300]; } heat_log;
static void heat_sink(int level, const char *line)
{
  (void)level;
  if (!strstr(line, "host limits")) return;
  __atomic_fetch_add(&heat_log.lines, 1, __ATOMIC_RELAXED);
  snprintf(heat_log.last, sizeof heat_log.last, "%s", line);
}

static void quiet(int level, const char *line) { (void)level; (void)line; }

// The override file through the worker, and the listener hearing a host limit change at the same cap.
static void test_heat_worker(void)
{
  put("/ov/sys/class/power_supply/battery/lrp", "360\n");
  char file[300];
  snprintf(file, sizeof file, "%s/ov/heat-override", base);
  char root[300];
  snprintf(root, sizeof root, "%s/ov", base);
  const br_thermal_limits l = sm8750();
  br_thermal_options o = { .root = root, .poll_ms = 20, .limits = &l, .heat_file = file };
  br_log_sink = heat_sink;
  br_thermal *t = br_thermal_open(&o);
  CHECK(t != NULL);
  if (!t) { br_log_sink = quiet; return; }
  memset(&seen, 0, sizeof seen);
  br_thermal_state st;
  br_thermal_get(t, &st);
  CHECK(st.heat_temp == 360 && LIMITS_ARE(st, 100, 0, 100));
  br_thermal_on_cap(t, on_cap, NULL);
  wait_ms(150);
  CHECK(seen.caps == 0);                                                  // nothing to tell: no step, no host limit
  put("/ov/sys/class/power_supply/battery/lrp", "375\n");                 // 37.5 C: clock 87 %, the cap stays 0
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(st.cap == 0 && st.heat_temp == 375 && LIMITS_ARE(st, 87, 0, 100));
  CHECK(seen.caps == 1 && seen.last_cap == 0 && seen.last_clock == 87);
  put("/ov/sys/class/power_supply/battery/lrp", "372\n");                 // inside the band: the same limits, no message
  wait_ms(150);
  CHECK(seen.caps == 1);
  // the override: its three numbers, the curve's temperature
  CHECK(heat_log.lines == 0);
  put("/ov/heat-override", "50 9 30\n");
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(st.heat_temp == 375 && LIMITS_ARE(st, 50, 9, 30) && st.cap == 0);
  CHECK(seen.caps == 2 && seen.last_clock == 50 && heat_log.lines == 1 && strstr(heat_log.last, "CPU clocks 50%, GPU level 9, charging 30%"));
  wait_ms(100);
  CHECK(heat_log.lines == 1);                                             // logged once, not at every poll
  put("/ov/heat-override", "60 3 100");
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 60, 3, 100) && seen.caps == 3 && heat_log.lines == 2);
  put("/ov/heat-override", "60 3\n");                                    // malformed: the curve
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 87, 0, 100) && seen.caps == 4 && heat_log.lines == 3 && strstr(heat_log.last, "again"));
  put("/ov/heat-override", "0 3 100\n");                                  // clock 0 is not a clock
  wait_ms(100);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 87, 0, 100) && heat_log.lines == 3);
  put("/ov/heat-override", "100 0 100 7\n");                              // too many numbers
  wait_ms(100);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 87, 0, 100));
  put("/ov/heat-override", "40 5 20\n");
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 40, 5, 20) && heat_log.lines == 4);
  CHECK(unlink(file) == 0);                                               // gone: the curve again
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 87, 0, 100) && seen.caps == 6 && heat_log.lines == 5);
  br_thermal_close(t);
  // ONEIOS_THERMAL_CAP=0: no host limit either, override or not
  put("/ov/heat-override", "40 5 20\n");
  setenv("ONEIOS_THERMAL_CAP", "0", 1);
  t = br_thermal_open(&o);
  unsetenv("ONEIOS_THERMAL_CAP");
  CHECK(t != NULL);
  if (t) {
    wait_ms(100);
    br_thermal_get(t, &st);
    CHECK(st.cap == 0 && st.util_pct == 100 && LIMITS_ARE(st, 100, 0, 100));
    br_thermal_close(t);
  }
  br_log_sink = quiet;
}

// ---- hostcap on a fake sysfs --------------------------------------------------------------------
static char hc[300];

static void hcput(const char *rel, const char *text)
{
  char full[400];
  snprintf(full, sizeof full, "/%s%s", strrchr(hc, '/') + 1, rel);
  put(full, text);
}

static long hcget(const char *rel)
{
  char path[600], text[32];
  snprintf(path, sizeof path, "%s%s", hc, rel);
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  long v = fgets(text, sizeof text, f) ? atol(text) : -2;
  fclose(f);
  return v;
}

#define P0 "/sys/devices/system/cpu/cpufreq/policy0/"
#define P6 "/sys/devices/system/cpu/cpufreq/policy6/"
#define GPU "/sys/class/kgsl/kgsl-3d0/"
#define BATT "/sys/class/power_supply/battery/"

static void hc_tree(void)
{
  hcput(P0 "scaling_available_frequencies", "384000 556800 748800 960000 1152000 1363200 1555200 1785600 1996800 2227200 2400000 2745600 2918400 3072000 3321600 3532800 \n");
  hcput(P0 "cpuinfo_max_freq", "3532800\n");
  hcput(P0 "scaling_max_freq", "3532800\n");
  // listed from the top, as some kernels do
  hcput(P6 "scaling_available_frequencies", "4473600 4281600 4089600 3840000 3072000 2822400 2630400 2438400 2150400 1996800 1766400 1536000 1305600 1056000 825600 633600 480000\n");
  hcput(P6 "cpuinfo_max_freq", "4473600\n");
  hcput(P6 "scaling_max_freq", "4473600\n");
  hcput(GPU "thermal_pwrlevel", "0\n");
  hcput(GPU "num_pwrlevels", "15\n");
  hcput(BATT "siop_level", "80\n");
}

static br_thermal_state limits_state(unsigned clock, unsigned gpu, unsigned charge)
{
  br_thermal_state s;
  memset(&s, 0, sizeof s);
  s.heat_temp = 392; s.util_pct = 100;
  s.clock_pct = clock; s.gpu_level = gpu; s.charge_pct = charge;
  return s;
}

static void test_hostcap(void)
{
  snprintf(hc, sizeof hc, "%s/hc", base);
  br_log_sink = heat_sink;
  hc_tree();
  heat_log.lines = 0;
  br_hostcap *h = br_hostcap_open(hc);
  CHECK(h != NULL && heat_log.lines == 1);
  CHECK(strstr(heat_log.last, "on: policy0 up to 3532800 kHz (16 steps), policy6 up to 4473600 kHz (17 steps), GPU level 0 of 15, charging 80%"));
  // nothing limited, nothing changed: no write (a value someone else set is left alone)
  hcput(GPU "thermal_pwrlevel", "3\n");
  br_thermal_state s = limits_state(100, 0, 100);
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 3532800 && hcget(GPU "thermal_pwrlevel") == 3 && hcget(BATT "siop_level") == 80 && heat_log.lines == 1);
  hcput(GPU "thermal_pwrlevel", "0\n");
  // 87 %: One UI's first cap on the first cluster
  s = limits_state(87, 0, 100);
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 3072000 && hcget(P6 "scaling_max_freq") == 3840000);
  CHECK(heat_log.lines == 2 && strstr(heat_log.last, "case 39.2 C: CPU clocks at most 87% (policy0 3072000, policy6 3840000 kHz), GPU not limited, charging not limited"));
  // not rewritten when it has not changed: a node set by someone else stays
  hcput(P0 "scaling_max_freq", "1111\n");
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 1111 && heat_log.lines == 2);
  s = limits_state(68, 4, 40);
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 2400000 && hcget(P6 "scaling_max_freq") == 2822400);
  CHECK(hcget(GPU "thermal_pwrlevel") == 4 && hcget(BATT "siop_level") == 40);
  CHECK(strstr(heat_log.last, "CPU clocks at most 68% (policy0 2400000, policy6 2822400 kHz), GPU level 4, charging 40%"));
  s = limits_state(33, 20, 90);                                              // the GPU level is clamped to the last one, charging never above the open value
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 1152000 && hcget(P6 "scaling_max_freq") == 1305600);
  CHECK(hcget(GPU "thermal_pwrlevel") == 14 && hcget(BATT "siop_level") == 80);
  s = limits_state(1, 0, 0);                                                 // never below the lowest clock; charging 0 is written
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 384000 && hcget(P6 "scaling_max_freq") == 480000 && hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 0);
  s = limits_state(100, 0, 100);                                             // no limit: the values found at open
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 3532800 && hcget(P6 "scaling_max_freq") == 4473600 && hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 80);
  CHECK(strstr(heat_log.last, "CPU clocks not limited"));
  // close puts back what open found, on the nodes this module changed
  s = limits_state(51, 7, 10);
  br_hostcap_apply(h, &s);
  CHECK(hcget(P0 "scaling_max_freq") == 1785600 && hcget(GPU "thermal_pwrlevel") == 7 && hcget(BATT "siop_level") == 10);
  br_hostcap_close(h);
  CHECK(hcget(P0 "scaling_max_freq") == 3532800 && hcget(P6 "scaling_max_freq") == 4473600 && hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 80);
  // a node this module never changed is not written back
  h = br_hostcap_open(hc);
  hcput(GPU "thermal_pwrlevel", "5\n");
  br_hostcap_close(h);
  CHECK(hcget(GPU "thermal_pwrlevel") == 5);
  hcput(GPU "thermal_pwrlevel", "0\n");
  br_hostcap_close(NULL);
  br_hostcap_apply(NULL, &s);
  // missing nodes: no available list (the lowest and the highest), no num_pwrlevels, no siop_level, no policy1 files
  char rm[1600];
  snprintf(rm, sizeof rm, "rm -f %s" GPU "num_pwrlevels %s" BATT "siop_level %s" P6 "scaling_available_frequencies %s" P0 "cpuinfo_max_freq", hc, hc, hc, hc);
  CHECK(system(rm) == 0);
  hcput("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", "2000000\n");   // a policy with no limits to choose from: left out
  hcput(P6 "cpuinfo_min_freq", "480000\n");
  h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "on: policy0 up to 3532800 kHz (16 steps), policy6 up to 4473600 kHz (2 steps), GPU level 0") && !strstr(heat_log.last, "charging"));
  s = limits_state(50, 40, 10);
  br_hostcap_apply(h, &s);
  CHECK(hcget(P6 "scaling_max_freq") == 480000 && hcget(P0 "scaling_max_freq") == 1555200);   // policy0's top is its list's last (cpuinfo_max_freq is gone)
  CHECK(hcget(GPU "thermal_pwrlevel") == 40 && hcget(BATT "siop_level") == -1);                  // no level count: not clamped; no siop_level: not made
  br_hostcap_close(h);
  CHECK(hcget(GPU "thermal_pwrlevel") == 0 && hcget(P6 "scaling_max_freq") == 4473600);
  // nothing at all
  char none[300];
  snprintf(none, sizeof none, "%s/hc-none", base);
  mkdir(none, 0755);
  heat_log.lines = 0;
  h = br_hostcap_open(none);
  CHECK(h != NULL && heat_log.lines == 1 && strstr(heat_log.last, "off: no cpufreq policy"));
  s = limits_state(50, 4, 10);
  br_hostcap_apply(h, &s);
  CHECK(heat_log.lines == 1);
  br_hostcap_close(h);
  br_log_sink = quiet;
}

int main(void)
{
  br_log_sink = quiet;
  snprintf(base, sizeof base, "/tmp/test_thermal.%d", (int)getpid());
  if (mkdir(base, 0755) && errno != EEXIST) { perror(base); return 1; }
  test_parse();
  test_rules();
  test_on_power();
  test_masks();
  test_s25();
  test_util();
  test_steps();
  test_sysfs();
  test_worker();
  test_heat_curve();
  test_heat_parse();
  test_heat_worker();
  test_hostcap();
  char cmd[300];
  snprintf(cmd, sizeof cmd, "rm -rf %s", base);
  if (system(cmd)) fprintf(stderr, "could not remove %s\n", base);
  printf("thermal: %d checks, %d failed\n", checks, failed);
  return failed ? 1 : 0;
}
