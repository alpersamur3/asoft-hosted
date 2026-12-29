// SPDX-License-Identifier: MIT
// Host tests of the thermal bridge: the limits parser, the rules and their hysteresis, the step's CPUs on the S24
// Ultra's and S25 Ultra's topologies, the steps' ceilings, the sysfs reader on a fake tree, the worker's two listeners,
// the host limits' curve, parser and override file, hostcap.c on a fake sysfs, and the port file's keys (tests/golden-s25.port.conf
// gives back the rules the engine had built in for the S25 Ultra's SoC).
#include "thermal.h"
#include "bridges/bridges.h"
#include "bridges/port.h"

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

// ---- the cap's dwell ----------------------------------------------------------------------------
static void test_dwell_cap(void)
{
  // dwell 0: every wanted step applies at once, lower or higher
  CHECK(br_thermal_dwell_cap(0, 2, 0, 0) == 0);
  CHECK(br_thermal_dwell_cap(0, 0, 0, 2) == 2);
  CHECK(br_thermal_dwell_cap(0, 2, 1000, 0) == 0);
}

static void test_dwell_cap_holds(void)
{
  // applied 2 since 0 ms, wanted 0 from 10 s on with a 120 s dwell: the step stays 2 ...
  CHECK(br_thermal_dwell_cap(120000, 2, 10000, 0) == 2);
  // ... until it has stood 120 s; from there on 0 applies
  CHECK(br_thermal_dwell_cap(120000, 2, 119999, 0) == 2);
  CHECK(br_thermal_dwell_cap(120000, 2, 120000, 0) == 0);
  // a raise applies at whatever moment
  CHECK(br_thermal_dwell_cap(120000, 0, 30000, 2) == 2);
  // equal steps pass through
  CHECK(br_thermal_dwell_cap(120000, 2, 5000, 2) == 2);
}

static void quiet(int level, const char *line);
static int dwell_open_lines;
static void dwell_sink(int level, const char *line)
{
  (void)level;
  if (strstr(line, "thermal: on:") && strstr(line, "; the step's dwell 600000 ms (thermal-cap-dwell-ms)")) __atomic_fetch_add(&dwell_open_lines, 1, __ATOMIC_RELAXED);
}

// The same heat and cool-down through the worker with and without a dwell, on its own fixture tree.
static void test_dwell_worker(void)
{
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  br_thermal_state st;
  put("/dw/sys/class/power_supply/battery/lrp", "350\n");
  char root[300];
  snprintf(root, sizeof root, "%s/dw", base);
  // a dwell far longer than the test: heating tells the step at once, cooling does not
  br_thermal_options o = { .root = root, .poll_ms = 20, .limits = &l, .cap_dwell_ms = 600000 };
  br_log_sink = dwell_sink;
  br_thermal *t = br_thermal_open(&o);
  br_log_sink = quiet;
  CHECK(t != NULL && dwell_open_lines == 1);
  if (!t) return;
  memset(&seen, 0, sizeof seen);
  br_thermal_on_cap(t, on_cap, NULL);
  br_thermal_on_report(t, on_report, NULL);
  put("/dw/sys/class/power_supply/battery/lrp", "462\n");
  wait_ms(200);
  CHECK(seen.caps == 1 && seen.last_cap == 2 && seen.last_level == BR_THERMAL_TRAPPING);
  put("/dw/sys/class/power_supply/battery/lrp", "300\n");
  wait_ms(250);
  br_thermal_get(t, &st);
  CHECK(st.level == BR_THERMAL_NOMINAL && seen.last_level == BR_THERMAL_NOMINAL);   // iOS sees the level at once
  CHECK(st.cap == 2 && st.util_pct == l.step_util[2]);                              // the step, and its own ceiling, held
  CHECK(seen.caps == 1 && seen.last_cap == 2);
  put("/dw/sys/class/power_supply/battery/lrp", "500\n");                          // a raise is not held
  wait_ms(250);
  br_thermal_get(t, &st);
  CHECK(st.cap == 3 && st.util_pct == l.step_util[3] && seen.caps == 2 && seen.last_cap == 3);
  put("/dw/sys/class/power_supply/battery/lrp", "300\n");
  wait_ms(250);
  br_thermal_get(t, &st);
  CHECK(st.cap == 3 && st.level == BR_THERMAL_NOMINAL && seen.caps == 2);
  br_thermal_close(t);
  // no dwell: the same cool-down tells the lower step
  put("/dw/sys/class/power_supply/battery/lrp", "350\n");
  o.cap_dwell_ms = 0;
  t = br_thermal_open(&o);
  CHECK(t != NULL);
  if (!t) return;
  memset(&seen, 0, sizeof seen);
  br_thermal_on_cap(t, on_cap, NULL);
  put("/dw/sys/class/power_supply/battery/lrp", "462\n");
  wait_ms(200);
  CHECK(seen.caps == 1 && seen.last_cap == 2);
  put("/dw/sys/class/power_supply/battery/lrp", "300\n");
  wait_ms(250);
  br_thermal_get(t, &st);
  CHECK(st.cap == 0 && st.util_pct == l.step_util[0] && seen.caps == 2 && seen.last_cap == 0);
  br_thermal_close(t);
}

// ---- the host limits ----------------------------------------------------------------------------
static const char *golden_file(void)
{
  static const char *const where[] = { "../tests/golden-s25.port.conf", "tests/golden-s25.port.conf", "../bridges/tests/golden-s25.port.conf" };
  for (unsigned i = 0; i < 3; i++) if (access(where[i], R_OK) == 0) return where[i];
  return NULL;
}

static void load_golden(void)
{
  char why[160];
  const char *path = golden_file();
  if (!path || br_port_load(path, why, sizeof why)) { fprintf(stderr, "no golden port file: %s\n", path ? why : "not found"); exit(1); }
}

// The S25 Ultra's rules: the golden port file's thermal.* over the defaults, as the engine takes them (no ONEIOS_THERMAL_* is set here).
static br_thermal_limits sm8750(void)
{
  br_thermal_limits l;
  load_golden();
  br_thermal_limits_phone(&l);
  br_port_clear();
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
  br_thermal_limits_phone(&plain);                                       // no port: the defaults, whatever the phone
  CHECK(plain.nheat == 0 && plain.skin[0] == 390 && plain.soc[0] == 950 && plain.step_util[3] == 100);
  const br_thermal_limits l = sm8750();
  CHECK(l.nheat == 11 && l.heat_hyst == 5 && l.heat[0].from == 380 && l.heat[10].from == 490 && l.skin[0] == 430 && l.step_util[3] == 50);
  CHECK(l.skin_step_from[0] == BR_THERMAL_HEAVY);                        // the 4.47 GHz cores stay until 47 C
  // each stair, from nothing
  static const struct { int32_t t; unsigned clock, gpu, charge; } stairs[] = {
    { 300, 100, 0, 100 }, { 379, 100, 0, 100 }, { 380, 100, 0, 60 }, { 390, 100, 0, 40 }, { 400, 100, 0, 20 }, { 410, 100, 0, 10 },
    { 420, 100, 0, 0 }, { 439, 100, 0, 0 }, { 440, 93, 1, 0 }, { 450, 85, 3, 0 }, { 460, 75, 5, 0 }, { 470, 65, 8, 0 },
    { 480, 57, 10, 0 }, { 490, 51, 12, 0 }, { 560, 51, 12, 0 },
  };
  for (unsigned i = 0; i < sizeof stairs / sizeof stairs[0]; i++) {
    s = decide_at(&l, stairs[i].t, NULL);
    CHECK(s.heat_temp == stairs[i].t && LIMITS_ARE(s, stairs[i].clock, stairs[i].gpu, stairs[i].charge));
  }
  // heating is followed at once, cooling 0.5 C behind: 44.1 C is held down to 43.6 C, 43.5 C is followed as 44.0 C, 43.4 C as 43.9 C
  s = decide_at(&l, 360, NULL);
  s = decide_at(&l, 441, &s);
  CHECK(s.heat_temp == 441 && LIMITS_ARE(s, 93, 1, 0));
  s = decide_at(&l, 440, &s);
  CHECK(s.heat_temp == 441 && LIMITS_ARE(s, 93, 1, 0));
  s = decide_at(&l, 436, &s);
  CHECK(s.heat_temp == 441 && LIMITS_ARE(s, 93, 1, 0));
  s = decide_at(&l, 435, &s);
  CHECK(s.heat_temp == 440 && LIMITS_ARE(s, 93, 1, 0));                   // below 441 - 5: followed 5 behind
  s = decide_at(&l, 434, &s);
  CHECK(s.heat_temp == 439 && LIMITS_ARE(s, 100, 0, 0));
  s = decide_at(&l, 390, &s);
  CHECK(s.heat_temp == 395 && LIMITS_ARE(s, 100, 0, 40));
  s = decide_at(&l, 392, &s);
  CHECK(s.heat_temp == 395);                                              // inside the band: held
  s = decide_at(&l, 396, &s);
  CHECK(s.heat_temp == 396);                                              // heating: at once
  s = decide_at(&l, 300, &s);
  CHECK(s.heat_temp == 305 && LIMITS_ARE(s, 100, 0, 100));
  // an unknown temperature keeps the last one and its limits; with nothing before it there are none
  s = decide_at(&l, 450, NULL);
  const br_thermal_state warm = s;
  s = decide_at(&l, BR_THERMAL_UNKNOWN, &warm);
  CHECK(s.heat_temp == 450 && LIMITS_ARE(s, 85, 3, 0));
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
  s = decide_at(&l, 545, NULL);
  CHECK(s.cap == 3 && s.util_pct == 50 && LIMITS_ARE(s, 51, 12, 0));
  s = decide_at(&l, 505, NULL);
  CHECK(s.cap == 2 && s.util_pct == 70 && LIMITS_ARE(s, 51, 12, 0));
  s = decide_at(&l, 485, NULL);
  CHECK(s.cap == 1 && s.util_pct == 100 && LIMITS_ARE(s, 57, 10, 0));
}

// The S25's SoC and step rules (2026-11-17 18:05): the kernel's passive trip (the zone flat at 105.0 C) gives nothing,
// 110 C heavy and step 1, held down to 107 C; the case takes the P cores away from heavy only (47 C, 49 on power).
static void test_sm8750_steps(void)
{
  const br_thermal_limits l = sm8750();
  CHECK(l.soc[0] == 1100 && l.soc[1] == 1150 && l.soc_hyst == 30);
  br_thermal_state s, n;
  br_thermal_raw r = raw_with(410, 1050, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_NOMINAL && s.soc_level == BR_THERMAL_NOMINAL && s.cap == 0);
  r = raw_with(410, 1100, 300);
  br_thermal_decide(&l, &r, &s, &n);
  CHECK(n.level == BR_THERMAL_HEAVY && n.reason == BR_THERMAL_BY_SOC && n.cap == 1 && n.util_pct == 100);
  r = raw_with(410, 1071, 300);
  br_thermal_decide(&l, &r, &n, &s);
  CHECK(s.soc_level == BR_THERMAL_HEAVY && s.cap == 1);                  // 3 C back
  r = raw_with(410, 1050, 300);
  br_thermal_decide(&l, &r, &s, &n);
  CHECK(n.soc_level == BR_THERMAL_NOMINAL && n.cap == 0);                // the trip's flat 105 C: released
  r = raw_with(410, 1150, 300);
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_TRAPPING && s.cap == 2 && s.util_pct == 70);
  // the case off power: moderate 45 C no step, heavy 47 C step 1, trapping 50 C 70%, sleeping 54 C 50%
  static const struct { int32_t skin; unsigned level, cap, util; } cs[] = {
    { 449, BR_THERMAL_LIGHT, 0, 100 }, { 455, BR_THERMAL_MODERATE, 0, 100 }, { 469, BR_THERMAL_MODERATE, 0, 100 },
    { 470, BR_THERMAL_HEAVY, 1, 100 }, { 500, BR_THERMAL_TRAPPING, 2, 70 }, { 540, BR_THERMAL_SLEEPING, 3, 50 },
  };
  for (unsigned i = 0; i < sizeof cs / sizeof cs[0]; i++) {
    r = raw_with(cs[i].skin, 500, 300);
    br_thermal_decide(&l, &r, NULL, &s);
    CHECK(s.level == cs[i].level && s.cap == cs[i].cap && s.util_pct == cs[i].util);
  }
  // on power, 2 C more: 47.5 C (session 17:57) moderate without a step, 49 C heavy and step 1
  r = raw_with(475, 500, 300);
  r.on_power = 1;
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_MODERATE && s.cap == 0);
  r = raw_with(490, 500, 300);
  r.on_power = 1;
  br_thermal_decide(&l, &r, NULL, &s);
  CHECK(s.level == BR_THERMAL_HEAVY && s.cap == 1 && s.util_pct == 100);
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
  if (!strstr(line, "host limits") && !strstr(line, "touch boost")) return;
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
  put("/ov/sys/class/power_supply/battery/lrp", "385\n");                 // 38.5 C: charging 60 %, the clock free, the cap 0
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(st.cap == 0 && st.heat_temp == 385 && LIMITS_ARE(st, 100, 0, 60));
  CHECK(seen.caps == 1 && seen.last_cap == 0 && seen.last_clock == 100);
  put("/ov/sys/class/power_supply/battery/lrp", "382\n");                 // inside the band: the same limits, no message
  wait_ms(150);
  CHECK(seen.caps == 1);
  // the override: its three numbers, the curve's temperature
  CHECK(heat_log.lines == 0);
  put("/ov/heat-override", "50 9 30\n");
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(st.heat_temp == 385 && LIMITS_ARE(st, 50, 9, 30) && st.cap == 0);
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
  CHECK(LIMITS_ARE(st, 100, 0, 60) && seen.caps == 4 && heat_log.lines == 3 && strstr(heat_log.last, "again"));
  put("/ov/heat-override", "0 3 100\n");                                  // clock 0 is not a clock
  wait_ms(100);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 100, 0, 60) && heat_log.lines == 3);
  put("/ov/heat-override", "100 0 100 7\n");                              // too many numbers
  wait_ms(100);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 100, 0, 60));
  put("/ov/heat-override", "40 5 20\n");
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 40, 5, 20) && heat_log.lines == 4);
  CHECK(unlink(file) == 0);                                               // gone: the curve again
  wait_ms(200);
  br_thermal_get(t, &st);
  CHECK(LIMITS_ARE(st, 100, 0, 60) && seen.caps == 6 && heat_log.lines == 5);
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


// ---- the port file's keys -----------------------------------------------------------------------
// The S25 Ultra's rules as the engine had them in its code before the port file (br_thermal_limits_soc "SM8750"), kept here as
// literals: the golden port file must give back exactly these.
static const br_thermal_limits old_s25 = {
  .skin = { 430, 450, 470, 500, 540 }, .skin_hyst = 20, .skin_on_power = 20, .soc = { 1100, 1150 }, .soc_hyst = 30,
  .battery = { 450, 500 }, .battery_hyst = 20, .skin_step_from = { BR_THERMAL_HEAVY, BR_THERMAL_TRAPPING, BR_THERMAL_SLEEPING },
  .step_util = { 100, 100, 70, 50 },
  .heat = { { 380, 100, 0, 60 }, { 390, 100, 0, 40 }, { 400, 100, 0, 20 }, { 410, 100, 0, 10 }, { 420, 100, 0, 0 }, { 440, 93, 1, 0 },
            { 450, 85, 3, 0 }, { 460, 75, 5, 0 }, { 470, 65, 8, 0 }, { 480, 57, 10, 0 }, { 490, 51, 12, 0 } },
  .nheat = 11, .heat_hyst = 5,
};

static bool same_limits(const br_thermal_limits *a, const br_thermal_limits *b)
{
  if (memcmp(a->skin, b->skin, sizeof a->skin) || a->skin_hyst != b->skin_hyst || a->skin_on_power != b->skin_on_power || memcmp(a->soc, b->soc, sizeof a->soc) ||
      a->soc_hyst != b->soc_hyst || memcmp(a->battery, b->battery, sizeof a->battery) || a->battery_hyst != b->battery_hyst ||
      memcmp(a->skin_step_from, b->skin_step_from, sizeof a->skin_step_from) || memcmp(a->step_util, b->step_util, sizeof a->step_util) ||
      a->nheat != b->nheat || a->heat_hyst != b->heat_hyst) return false;
  for (unsigned k = 0; k < a->nheat; k++)
    if (a->heat[k].from != b->heat[k].from || a->heat[k].clock_pct != b->heat[k].clock_pct || a->heat[k].gpu_level != b->heat[k].gpu_level ||
        a->heat[k].charge_pct != b->heat[k].charge_pct) return false;
  return true;
}

static void port_text(const char *text)
{
  char why[160];
  if (br_port_load_text(text, strlen(text), why, sizeof why)) { fprintf(stderr, "port text refused: %s\n", why); exit(1); }
}

static br_thermal_limits limits_with(const char *text)
{
  br_thermal_limits l;
  port_text(text);
  br_thermal_limits_phone(&l);
  br_port_clear();
  return l;
}

static unsigned said;
static void said_sink(int level, const char *line) { (void)level; (void)line; said++; }

static void test_port_limits(void)
{
  br_thermal_limits plain, l;
  br_thermal_limits_default(&plain);
  // no port: the defaults of the code, and the same through the session's entry
  br_port_clear();
  br_thermal_limits_phone(&l);
  CHECK(same_limits(&l, &plain) && plain.skin[0] == 390 && plain.skin[4] == 500 && plain.skin_on_power == 0 && plain.soc[0] == 950 && plain.soc[1] == 1050 &&
        plain.soc_hyst == 50 && plain.step_util[0] == 100 && plain.step_util[3] == 100 && plain.nheat == 0 && plain.heat_hyst == 5);
  // the golden file: the S25 Ultra's rules the code had, number for number
  load_golden();
  br_thermal_limits_phone(&l);
  CHECK(same_limits(&l, &old_s25));
  CHECK(l.nheat == 11 && l.heat[0].from == 380 && l.heat[10].from == 490 && l.heat[10].clock_pct == 51 && l.heat[10].gpu_level == 12);
  br_port_clear();
  // a port with none of the thermal keys is the defaults (the phone's SoC no longer decides anything)
  l = limits_with("port.id=x/y\npanel.hz=90\n");
  CHECK(same_limits(&l, &plain));
  // each key on its own over the defaults
  l = limits_with("thermal.skin=400,420,440,460,480\n");
  CHECK(l.skin[0] == 400 && l.skin[4] == 480 && l.skin_on_power == 0 && l.soc[0] == 950);
  l = limits_with("thermal.skin_hyst=30\nthermal.skin_on_power=10\nthermal.soc=900,1000\nthermal.soc_hyst=10\nthermal.battery=400,480\nthermal.battery_hyst=5\n");
  CHECK(l.skin_hyst == 30 && l.skin_on_power == 10 && l.soc[0] == 900 && l.soc[1] == 1000 && l.soc_hyst == 10 && l.battery[0] == 400 && l.battery[1] == 480 &&
        l.battery_hyst == 5 && l.skin[0] == 390);
  l = limits_with("thermal.skin_step_from=light,heavy,sleeping\nthermal.step_util=100,90,90,50\n");
  CHECK(l.skin_step_from[0] == BR_THERMAL_LIGHT && l.skin_step_from[1] == BR_THERMAL_HEAVY && l.skin_step_from[2] == BR_THERMAL_SLEEPING &&
        l.step_util[1] == 90 && l.step_util[2] == 90 && l.step_util[3] == 50);
  l = limits_with("thermal.heat=38:100:0:60,40.5:90:2:0\nthermal.heat_hyst=10\n");
  CHECK(l.nheat == 2 && l.heat[0].from == 380 && l.heat[0].charge_pct == 60 && l.heat[1].from == 405 && l.heat[1].clock_pct == 90 && l.heat[1].gpu_level == 2 && l.heat_hyst == 10);
  // an empty thermal.heat is "no host limits", even over a table
  l = old_s25;
  port_text("thermal.heat=\n");
  br_thermal_limits_from_port(&l);
  CHECK(l.nheat == 0 && l.skin[0] == 430 && l.step_util[3] == 50);
  br_port_clear();
  l = limits_with("thermal.heat=\n");
  CHECK(l.nheat == 0 && same_limits(&l, &plain));
  // a value of the wrong shape, range or order: said, and the default stays for that key only
  br_log_sink = said_sink;
  static const char *const bad[] = {
    "thermal.skin=400,420,440,460\n", "thermal.skin=400,400,440,460,480\n", "thermal.skin=299,420,440,460,480\n", "thermal.skin=400,420,440,460,651\n",
    "thermal.skin=\n", "thermal.skin_hyst=101\n", "thermal.skin_hyst=\n", "thermal.skin_on_power=61\n", "thermal.soc=799,1000\n", "thermal.soc=1000,900\n",
    "thermal.soc=900\n", "thermal.soc_hyst=x\n", "thermal.battery=349,500\n", "thermal.battery=500,450\n", "thermal.battery_hyst=-1\n",
    "thermal.skin_step_from=heavy,trapping\n", "thermal.skin_step_from=heavy,light,sleeping\n", "thermal.skin_step_from=heavy,trapping,bogus\n",
    "thermal.skin_step_from=\n", "thermal.step_util=100,100,70\n", "thermal.step_util=50,60,70,80\n", "thermal.step_util=100,100,100,9\n",
    "thermal.heat=38:100:0:60,38:90:2:0\n", "thermal.heat=38.3:100:0:60\n", "thermal.heat=19:100:0:60\n", "thermal.heat=70:100:0:60\n", "thermal.heat=38:9:0:60\n",
    "thermal.heat=38:100:32:60\n", "thermal.heat=38:100:0:101\n", "thermal.heat=38:100:0\n", "thermal.heat=0\n", "thermal.heat=off\n",
    "thermal.heat=30:100:0:60,31:100:0:60,32:100:0:60,33:100:0:60,34:100:0:60,35:100:0:60,36:100:0:60,37:100:0:60,38:100:0:60,39:100:0:60,40:100:0:60,41:100:0:60,42:100:0:60\n",
    "thermal.heat_hyst=51\n",
  };
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
    said = 0;
    l = limits_with(bad[i]);
    if (!same_limits(&l, &plain)) fprintf(stderr, "  %s changed the limits\n", bad[i]);
    CHECK(same_limits(&l, &plain));
    CHECK(said >= 1);
  }
  br_log_sink = quiet;
  // one bad key does not take the good ones with it
  br_log_sink = said_sink;
  l = limits_with("thermal.skin=400,400,440,460,480\nthermal.soc_hyst=10\n");
  CHECK(l.skin[0] == 390 && l.soc_hyst == 10);
  br_log_sink = quiet;
  // the environment wins over the file
  load_golden();
  setenv("ONEIOS_THERMAL_SKIN", "39,42,44,46,50", 1);
  setenv("ASOFT_THERMAL_SKIN_ON_POWER", "0", 1);
  setenv("ONEIOS_THERMAL_SOC", "95,105", 1);
  br_thermal_limits_phone(&l);
  CHECK(l.skin[0] == 390 && l.skin[4] == 500 && l.skin_on_power == 0 && l.soc[0] == 950 && l.soc[1] == 1050);
  CHECK(l.soc_hyst == 30 && l.nheat == 11 && l.step_util[2] == 70 && l.battery[0] == 450);        // what the environment did not name stays the file's
  setenv("ASOFT_THERMAL_HEAT", "off", 1);
  setenv("ONEIOS_THERMAL_BATTERY", "44,49", 1);
  br_thermal_limits_phone(&l);
  CHECK(l.nheat == 0 && l.battery[0] == 440 && l.battery[1] == 490);
  setenv("ASOFT_THERMAL_HEAT", "40:50:5:10", 1);
  br_thermal_limits_phone(&l);
  CHECK(l.nheat == 1 && l.heat[0].from == 400 && l.heat[0].clock_pct == 50);
  unsetenv("ONEIOS_THERMAL_SKIN"); unsetenv("ASOFT_THERMAL_SKIN_ON_POWER"); unsetenv("ONEIOS_THERMAL_SOC"); unsetenv("ASOFT_THERMAL_HEAT"); unsetenv("ONEIOS_THERMAL_BATTERY");
  br_port_clear();
  // br_thermal_limits_from_port alone: nothing without a port, and the port's rules over what it is given
  l = plain;
  br_thermal_limits_from_port(&l);
  CHECK(same_limits(&l, &plain));
  port_text("thermal.soc_hyst=7\n");
  br_thermal_limits_from_port(&l);
  CHECK(l.soc_hyst == 7 && l.skin[0] == 390);
  br_port_clear();
}

// The zone types and the case sensors' nodes, in a tree of their own.
static char pz[300];
static void put_pz(const char *rel, const char *text)
{
  char full[400];
  snprintf(full, sizeof full, "/%s%s", strrchr(pz, '/') + 1, rel);
  put(full, text);
}
static void zone_pz(unsigned n, const char *type, long milli)
{
  char rel[128], text[32];
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/type", n);
  snprintf(text, sizeof text, "%s\n", type);
  put_pz(rel, text);
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/temp", n);
  snprintf(text, sizeof text, "%ld\n", milli);
  put_pz(rel, text);
}

static void test_port_sensors(void)
{
  snprintf(pz, sizeof pz, "%s/pz", base);
  zone_pz(0, "cpu-1-2-1", 61500);
  zone_pz(1, "cpuss-0", 40000);
  zone_pz(2, "gpuss-0", 55000);
  zone_pz(3, "ddr", 45000);
  zone_pz(4, "xo-therm", 33204);
  zone_pz(5, "cpu0", 77000);                  // not a prefix of anything the defaults take
  zone_pz(6, "tsens_tz_sensor3", 80000);
  zone_pz(7, "aoss-0", 30000);
  put_pz("/sys/class/sec/sec-ap-thermistor/temperature", "362\n");
  put_pz("/sys/class/power_supply/battery/lrp", "401\n");
  put_pz("/sys/class/power_supply/battery/temp", "331\n");
  put_pz("/odd/board", "355\n");
  put_pz("/sys/class/foo/case", "412\n");
  br_thermal_sensors s;
  br_thermal_raw r;
  br_port_clear();
  // no port: the groups the engine had
  CHECK(br_thermal_find(pz, &s) == 0 && s.nzone == 5 && !strcmp(s.board, "/sys/class/sec/sec-ap-thermistor/temperature") && !strcmp(s.charger, "/sys/class/power_supply/battery/lrp"));
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 615 && r.gpu == 550 && r.ddr == 450 && r.xo == 332 && r.soc == 615 && r.ap == 362 && r.lrp == 401 && r.skin == 401 && r.battery == 331);
  // the golden file says the same names: the same zones, the same readings
  load_golden();
  br_thermal_sensors g;
  br_thermal_raw gr;
  CHECK(br_thermal_find(pz, &g) == 0 && g.nzone == 5 && !strcmp(g.board, s.board) && !strcmp(g.charger, s.charger));
  br_thermal_read(&g, &gr);
  CHECK(!memcmp(&gr, &r, sizeof r) || (gr.cpu == r.cpu && gr.gpu == r.gpu && gr.ddr == r.ddr && gr.xo == r.xo && gr.soc == r.soc && gr.ap == r.ap && gr.lrp == r.lrp && gr.skin == r.skin));
  for (unsigned i = 0; i < g.nzone; i++) CHECK(g.zone[i].group == s.zone[i].group);
  br_port_clear();
  // a prefix ends in '-', anything else is the whole type
  port_text("thermal.zone_cpu=cpuss-\nthermal.zone_gpu=\nthermal.zone_ddr=ddr,aoss-0\nthermal.zone_xo=cpu0\n");
  CHECK(br_thermal_find(pz, &s) == 0 && s.nzone == 4);                      // cpuss-0, ddr, aoss-0, cpu0
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 400 && r.gpu == BR_THERMAL_UNKNOWN && r.ddr == 450 && r.xo == 770 && r.soc == 450 && !strcmp(r.soc_zone, "ddr"));   // aoss-0 (30 C) loses to ddr; cpu0 is the xo group here
  port_text("thermal.zone_cpu=cpu\n");                                      // no '-': exact, and there is no zone of that type
  CHECK(br_thermal_find(pz, &s) == 0 && s.nzone == 3);                      // gpuss-0, ddr and xo-therm from the defaults
  port_text("thermal.zone_cpu=tsens_tz_sensor3,cpu-\n");
  CHECK(br_thermal_find(pz, &s) == 0);
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 800);                                                      // 80.0 C: the exact name and the prefix both count
  port_text("thermal.zone_cpu=Cpu-\n");                                     // a bad name: the default list
  br_log_sink = said_sink;
  CHECK(br_thermal_find(pz, &s) == 0 && s.nzone == 5);
  br_log_sink = quiet;
  // the case sensors: the port's nodes; an empty key = the phone has no such sensor
  port_text("thermal.case_board=/sys/class/foo/case\nthermal.case_charger=\n");
  CHECK(br_thermal_find(pz, &s) == 0 && !strcmp(s.board, "/sys/class/foo/case") && s.charger[0] == 0);
  br_thermal_read(&s, &r);
  CHECK(r.ap == 412 && r.lrp == BR_THERMAL_UNKNOWN && r.skin == 412 && r.battery == 331);
  port_text("thermal.case_board=\n");                                       // no board node, the charger's by default
  CHECK(br_thermal_find(pz, &s) == 0 && s.board[0] == 0);
  br_thermal_read(&s, &r);
  CHECK(r.ap == BR_THERMAL_UNKNOWN && r.lrp == 401 && r.skin == 401);
  port_text("thermal.case_board=/odd/board\n");                             // not under /sys: refused, the default node is used
  br_log_sink = said_sink;
  CHECK(br_thermal_find(pz, &s) == 0 && !strcmp(s.board, "/sys/class/sec/sec-ap-thermistor/temperature"));
  br_log_sink = quiet;
  port_text("thermal.case_board=\nthermal.case_charger=\nthermal.zone_cpu=\nthermal.zone_gpu=\nthermal.zone_ddr=\nthermal.zone_xo=\n");
  CHECK(br_thermal_find(pz, &s) == 0 && s.nzone == 0);                      // only the battery's own temperature is left
  br_thermal_read(&s, &r);
  CHECK(r.battery == 331 && r.skin == BR_THERMAL_UNKNOWN && r.soc == BR_THERMAL_UNKNOWN);
  br_port_clear();
}

// The Galaxy S26 Ultra's cpu-hw-trip-0 and cpu-hw-trip-1 read 105 C always: never a sensor, with or without a port.
static void test_trip_zones(void)
{
  static const struct { const char *type; long milli; } z[] = {
    { "cpu-0-5-1", 40500 }, { "cpu-hw-trip-0", 105000 }, { "cpu-hw-trip-1", 105000 }, { "gpuss-0", 37400 }, { "ddr", 37400 },
  };
  char rel[128], text[32], root[300];
  for (unsigned i = 0; i < sizeof z / sizeof z[0]; i++) {
    snprintf(rel, sizeof rel, "/trip/sys/class/thermal/thermal_zone%u/type", i);
    snprintf(text, sizeof text, "%s\n", z[i].type);
    put(rel, text);
    snprintf(rel, sizeof rel, "/trip/sys/class/thermal/thermal_zone%u/temp", i);
    snprintf(text, sizeof text, "%ld\n", z[i].milli);
    put(rel, text);
  }
  put("/trip/sys/class/power_supply/battery/lrp", "324\n");
  snprintf(root, sizeof root, "%s/trip", base);
  br_thermal_sensors s;
  br_thermal_raw r;
  br_port_clear();
  CHECK(br_thermal_find(root, &s) == 0 && s.nzone == 3);
  for (unsigned i = 0; i < s.nzone; i++) CHECK(strncmp(s.zone[i].type, "cpu-hw-trip", 11));
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 405 && r.soc == 405 && !strcmp(r.soc_zone, "cpu-0-5-1"));
  // a port that names them is not followed
  port_text("thermal.zone_cpu=cpu-hw-trip-0,cpu-\n");
  CHECK(br_thermal_find(root, &s) == 0 && s.nzone == 3);
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 405 && r.soc == 405);
  br_port_clear();
  // a real CPU zone at 105.5 C still counts
  put("/trip/sys/class/thermal/thermal_zone0/temp", "105500\n");
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 1055 && r.soc == 1055 && !strcmp(r.soc_zone, "cpu-0-5-1"));
}

// hostcap's two nodes by the port.
static void test_port_hostcap(void)
{
  snprintf(hc, sizeof hc, "%s/hcp", base);
  hc_tree();                                                                // policy0/6, kgsl-3d0 and battery/siop_level
  hcput("/sys/class/kgsl/other0/thermal_pwrlevel", "0\n");
  hcput("/sys/class/kgsl/other0/num_pwrlevels", "6\n");
  hcput("/sys/class/power_supply/bms/charge_cap", "90\n");
  br_log_sink = heat_sink;
  br_thermal_state s = limits_state(80, 4, 40);
  // the golden file: the nodes the code had
  load_golden();
  br_hostcap *h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "GPU level 0 of 15, charging 80%"));
  br_hostcap_apply(h, &s);
  CHECK(hcget(GPU "thermal_pwrlevel") == 4 && hcget(BATT "siop_level") == 40 && hcget("/sys/class/kgsl/other0/thermal_pwrlevel") == 0);
  br_hostcap_close(h);
  CHECK(hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 80);
  // other nodes
  port_text("gpu.sysfs=/sys/class/kgsl/other0\nbattery.charge_limit=/sys/class/power_supply/bms/charge_cap\n");
  h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "GPU level 0 of 6, charging 90%"));
  s = limits_state(100, 9, 40);                                             // 9 is past the last of 6 levels: clamped to 5
  br_hostcap_apply(h, &s);
  CHECK(hcget("/sys/class/kgsl/other0/thermal_pwrlevel") == 5 && hcget("/sys/class/power_supply/bms/charge_cap") == 40 && hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 80);
  br_hostcap_close(h);
  CHECK(hcget("/sys/class/kgsl/other0/thermal_pwrlevel") == 0 && hcget("/sys/class/power_supply/bms/charge_cap") == 90);
  // empty: this phone has neither, and nothing is written to the defaults either
  port_text("gpu.sysfs=\nbattery.charge_limit=\n");
  h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "on: policy0") && !strstr(heat_log.last, "GPU level") && !strstr(heat_log.last, "charging"));
  s = limits_state(80, 4, 40);
  br_hostcap_apply(h, &s);
  CHECK(hcget(GPU "thermal_pwrlevel") == 0 && hcget(BATT "siop_level") == 80 && hcget(P0 "scaling_max_freq") != 3532800);
  br_hostcap_close(h);
  // a key of the wrong shape: said, and the defaults are the nodes
  port_text("gpu.sysfs=/dev/kgsl\nbattery.charge_limit=/sys/class/power_supply/battery\n");
  h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "GPU level 0 of 15, charging 80%"));
  br_hostcap_close(h);
  // only one of the two keys: the other keeps its default
  port_text("battery.charge_limit=\n");
  h = br_hostcap_open(hc);
  CHECK(h != NULL && strstr(heat_log.last, "GPU level 0 of 15") && !strstr(heat_log.last, "charging"));
  br_hostcap_close(h);
  br_port_clear();
  br_log_sink = quiet;
}

static void test_touchboost(void)
{
  snprintf(hc, sizeof hc, "%s/tb", base);
  br_log_sink = heat_sink;
  hc_tree();
  hcput(P0 "scaling_min_freq", "384000\n");
  hcput(P6 "scaling_min_freq", "480000\n");
  CHECK(br_touchboost_open(hc, 0, 300) == NULL);                           // touch-boost=0: off
  CHECK(br_touchboost_open(hc, 60, 0) == NULL);
  heat_log.lines = 0;
  br_touchboost *b = br_touchboost_open(hc, 60, 150);
  CHECK(b != NULL && heat_log.lines == 1);
  // 60 %: policy0's highest at most 2119680 kHz, policy6's at most 2684160 kHz
  CHECK(strstr(heat_log.last, "touch boost: on: while a finger is down and 150 ms after, the clusters' lowest clock at 60% of their top "
                              "(policy0 1996800 kHz, policy6 2630400 kHz)"));
  CHECK(hcget(P0 "scaling_min_freq") == 384000);                           // nothing before a touch
  // a gesture: frames every 8 ms for 200 ms, then the lift; the floor holds through it and 150 ms after
  br_touchboost_kick(b);
  wait_ms(30);
  CHECK(hcget(P0 "scaling_min_freq") == 1996800 && hcget(P6 "scaling_min_freq") == 2630400);
  for (int i = 0; i < 25; i++) { br_touchboost_kick(b); wait_ms(8); }
  CHECK(hcget(P0 "scaling_min_freq") == 1996800);
  wait_ms(80);
  CHECK(hcget(P0 "scaling_min_freq") == 1996800);                          // 80 ms after the last frame: still held
  wait_ms(150);
  CHECK(hcget(P0 "scaling_min_freq") == 384000 && hcget(P6 "scaling_min_freq") == 480000);   // back to what open found
  br_touchboost_stats st;
  br_touchboost_stats_get(b, &st);
  CHECK(st.kicks == 26 && st.boosts == 1 && st.held_ns >= 350000000ull && st.held_ns < 900000000ull);
  // a second touch: boosted again
  br_touchboost_kick(b);
  wait_ms(30);
  CHECK(hcget(P0 "scaling_min_freq") == 1996800);
  br_touchboost_stats_get(b, &st);
  CHECK(st.boosts == 2);
  // close while boosted: written back at once, the line with the counts
  br_touchboost_close(b);
  CHECK(hcget(P0 "scaling_min_freq") == 384000 && hcget(P6 "scaling_min_freq") == 480000);
  CHECK(strstr(heat_log.last, "touch boost: off: 2 boosts for 27 touch frames"));
  br_touchboost_kick(NULL);
  br_touchboost_close(NULL);
  // no scaling_min_freq anywhere: nothing to boost
  char rm[1600];
  snprintf(rm, sizeof rm, "rm -f %s" P0 "scaling_min_freq %s" P6 "scaling_min_freq", hc, hc);
  CHECK(system(rm) == 0);
  CHECK(br_touchboost_open(hc, 60, 300) == NULL);
  br_log_sink = quiet;
}

// The case sensor as a kernel thermal zone (thermal.zone_skin), for the phones that have no case node: the zones' type names,
// thousandths of a degree turned into tenths, a node that can be read wins, the hottest of several zones, a bad reading.
static char sk[300];
#define NO_NODES "thermal.case_charger=\nthermal.case_board=\n"            // a phone with neither case node
static void put_sk(const char *rel, const char *text)
{
  char full[400];
  snprintf(full, sizeof full, "/%s%s", strrchr(sk, '/') + 1, rel);
  put(full, text);
}
static void zone_sk(unsigned n, const char *type, long milli)
{
  char rel[128], text[32];
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/type", n);
  snprintf(text, sizeof text, "%s\n", type);
  put_sk(rel, text);
  snprintf(rel, sizeof rel, "/sys/class/thermal/thermal_zone%u/temp", n);
  snprintf(text, sizeof text, "%ld\n", milli);
  put_sk(rel, text);
}

static void test_skin_zones(void)
{
  snprintf(sk, sizeof sk, "%s/sk", base);
  zone_sk(0, "cpu-0-0-0", 50000);
  zone_sk(1, "quiet_therm", 33400);
  zone_sk(2, "skin-1", 36250);
  zone_sk(3, "skin-2", 35900);
  zone_sk(4, "pa_therm0", 41000);              // not named by any list below
  zone_sk(5, "hot_therm", 999999);             // a sensor that reads nonsense
  zone_sk(6, "off_therm", -273000);            // a sensor that is off
  put_sk("/sys/class/power_supply/battery/temp", "311\n");
  br_thermal_sensors s;
  br_thermal_raw r;
  br_port_clear();
  // no port, or a port that does not name the key: no zone is the case sensor, as before (the cpu zone is the only one found)
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 1 && !s.zone[0].skin);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && r.skin == BR_THERMAL_UNKNOWN && r.cpu == 500);
  port_text("thermal.zone_cpu=cpu-\n");
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 1);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && r.skin == BR_THERMAL_UNKNOWN);
  port_text("thermal.zone_skin=\n");                                       // empty: the phone says it has none
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 1);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && r.skin == BR_THERMAL_UNKNOWN);

  // one zone, by its whole type: 33.4 C, thousandths turned into tenths; it is the case when no node can be read
  port_text("thermal.zone_skin=quiet_therm\n");
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 2);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == 334 && r.skin == 334 && r.ap == BR_THERMAL_UNKNOWN && r.lrp == BR_THERMAL_UNKNOWN);
  CHECK(r.cpu == 500 && r.soc == 500);                                     // the cpu group is not touched
  // the case rule follows it: 43.5 C is moderate on the default steps
  zone_sk(1, "quiet_therm", 43550);
  br_thermal_read(&s, &r);
  CHECK(r.skin == 435);
  br_thermal_limits l;
  br_thermal_limits_default(&l);
  br_thermal_state st;
  br_thermal_decide(&l, &r, NULL, &st);
  CHECK(st.skin_level == BR_THERMAL_MODERATE && (st.reason & BR_THERMAL_BY_SKIN));
  zone_sk(1, "quiet_therm", 33400);

  // several zones, a prefix and a whole type: the hottest counts (skin-1, 36.25 C; pa_therm0 is not named)
  port_text("thermal.zone_skin=quiet_therm,skin-\n");
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 4);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == 362 && r.skin == 362);
  port_text("thermal.zone_skin=skin-1,skin-2,quiet_therm,pa_therm0\n");
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 5);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == 410 && r.skin == 410);

  // a node that can be read wins over the zones: the charger's, then the board's
  put_sk("/sys/class/sec/sec-ap-thermistor/temperature", "355\n");
  port_text("thermal.zone_skin=quiet_therm,skin-\n");
  CHECK(br_thermal_find(sk, &s) == 0);
  br_thermal_read(&s, &r);
  CHECK(r.ap == 355 && r.skin == 355 && r.skin_zone == 362);               // the board's node beats the zones' 36.2 C
  put_sk("/sys/class/power_supply/battery/lrp", "401\n");
  br_thermal_read(&s, &r);
  CHECK(r.lrp == 401 && r.skin == 401 && r.skin_zone == 362);              // and the charger's beats the board's
  put_sk("/sys/class/power_supply/battery/lrp", "-2730\n");                // a node that is off cannot be read: the next one counts
  br_thermal_read(&s, &r);
  CHECK(r.lrp == BR_THERMAL_UNKNOWN && r.skin == 355);
  port_text("thermal.zone_skin=quiet_therm,skin-\nthermal.case_board=\n");   // no board node either: the zones are all that is left
  CHECK(br_thermal_find(sk, &s) == 0 && s.board[0] == 0);
  br_thermal_read(&s, &r);
  CHECK(r.ap == BR_THERMAL_UNKNOWN && r.lrp == BR_THERMAL_UNKNOWN && r.skin == 362);
  put_sk("/sys/class/power_supply/battery/lrp", "401\n");
  br_thermal_read(&s, &r);
  CHECK(r.skin == 401);
  port_text("thermal.zone_skin=quiet_therm,skin-\nthermal.case_charger=\nthermal.case_board=\n");   // a phone with no case node at all
  CHECK(br_thermal_find(sk, &s) == 0 && s.board[0] == 0 && s.charger[0] == 0);
  br_thermal_read(&s, &r);
  CHECK(r.skin == 362);

  // from here on the case nodes are left out (NO_NODES), so only the zones can speak
  // a bad reading: a sensor that reads nonsense or is off is skipped like any other zone, the others still count
  port_text("thermal.zone_skin=hot_therm\n" NO_NODES);
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 2);                     // found, but nothing to read
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && r.skin == BR_THERMAL_UNKNOWN && r.battery == 311);
  port_text("thermal.zone_skin=off_therm\n" NO_NODES);
  CHECK(br_thermal_find(sk, &s) == 0);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && r.skin == BR_THERMAL_UNKNOWN);
  port_text("thermal.zone_skin=hot_therm,off_therm,quiet_therm\n" NO_NODES);
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 4);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == 334 && r.skin == 334);
  zone_sk(1, "quiet_therm", 0);                                            // 0.0 C is a reading, not a missing one
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == 0 && r.skin == 0);
  zone_sk(1, "quiet_therm", 33400);
  // a name of the wrong shape is refused as the other zone lists are: no zone is taken, and it is said once
  port_text("thermal.zone_skin=Skin-\n" NO_NODES);
  br_log_sink = said_sink;
  said = 0;
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 1);
  br_thermal_read(&s, &r);
  CHECK(r.skin_zone == BR_THERMAL_UNKNOWN && said >= 1);
  br_log_sink = quiet;
  // a zone may be a case sensor and in a group at once: cpu-0-0-0 is both
  port_text("thermal.zone_skin=cpu-0-0-0\n" NO_NODES);
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 1 && s.zone[0].skin && s.zone[0].group == 0);
  br_thermal_read(&s, &r);
  CHECK(r.cpu == 500 && r.skin_zone == 500 && r.skin == 500);
  // a zone only the case list takes is in no group
  port_text("thermal.zone_skin=pa_therm0\n" NO_NODES);
  CHECK(br_thermal_find(sk, &s) == 0 && s.nzone == 2);
  for (unsigned i = 0; i < s.nzone; i++) CHECK(!strcmp(s.zone[i].type, "pa_therm0") ? (s.zone[i].group == BR_THERMAL_NO_GROUP && s.zone[i].skin) : (s.zone[i].group == 0 && !s.zone[i].skin));
  br_thermal_read(&s, &r);
  CHECK(r.skin == 410 && r.soc == 500 && !strcmp(r.soc_zone, "cpu-0-0-0"));
  br_port_clear();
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
  test_dwell_cap();
  test_dwell_cap_holds();
  test_dwell_worker();
  test_heat_curve();
  test_sm8750_steps();
  test_heat_parse();
  test_heat_worker();
  test_hostcap();
  test_touchboost();
  test_port_limits();
  test_port_sensors();
  test_trip_zones();
  test_skin_zones();
  test_port_hostcap();
  char cmd[300];
  snprintf(cmd, sizeof cmd, "rm -rf %s", base);
  if (system(cmd)) fprintf(stderr, "could not remove %s\n", base);
  printf("thermal: %d checks, %d failed\n", checks, failed);
  return failed ? 1 : 0;
}
