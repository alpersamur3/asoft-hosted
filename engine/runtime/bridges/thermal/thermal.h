// SPDX-License-Identifier: MIT
// The thermal bridge: the phone's temperatures and a thermal pressure level for iOS, and the step by which
// xnuhost holds itself back. Reads Linux's thermal zones (/sys/class/thermal), Samsung's board thermistors
// (/sys/class/sec/sec-*-thermistor) and the battery's own sensors (/sys/class/power_supply/battery); thermal.c only
// reads. README.md here has the sensors, the levels and why.
//
// In a session One UI's system_server is gone, and with it Samsung's skin-temperature policy (SSRM). The kernel's
// own trips (the CPU and GPU junction at 90-110 C, LMh in hardware) keep running and cap every process, xnuhost's
// threads too. Nothing else acts on the case temperature: this bridge does. Inside xnuhost it holds back its own
// threads (the step) and, through hostcap.c, the one writer here, sets the host's clock, GPU and charging limits.
#ifndef ONEIOS_BRIDGE_THERMAL_H
#define ONEIOS_BRIDGE_THERMAL_H

#include <stdbool.h>
#include <stdint.h>

#define BR_THERMAL_UNKNOWN INT32_MIN      // a reading that is missing (all readings are tenths of a degree C)
#define BR_THERMAL_POLL_MS 5000u          // how often the sensors are read while someone listens
#define BR_THERMAL_REPORT_MS 30000u       // a sample is sent at least this often, and at once on a new level
#define BR_THERMAL_MAX_ZONES 96u
#define BR_THERMAL_HEAT_POINTS 12u

// iOS's thermal pressure levels (OSThermalNotification.h of the iPhoneOS SDK: kOSThermalPressureLevel*).
enum { BR_THERMAL_NOMINAL = 0, BR_THERMAL_LIGHT = 10, BR_THERMAL_MODERATE = 20, BR_THERMAL_HEAVY = 30, BR_THERMAL_TRAPPING = 40,
       BR_THERMAL_SLEEPING = 50 };
// Which rule set the level (br_thermal_state.reason).
enum { BR_THERMAL_BY_SKIN = 1u, BR_THERMAL_BY_SOC = 2u, BR_THERMAL_BY_BATTERY = 4u };

// One reading of every sensor, tenths of a degree C, BR_THERMAL_UNKNOWN when missing.
typedef struct {
  int32_t cpu, gpu, ddr, soc;             // the hottest CPU core or cluster zone, GPU zone, the DDR zone; soc = the hottest of the three
  char    soc_zone[24];                   // the zone that gave soc
  int32_t xo;                             // xo-therm: the crystal, near the SoC on the board
  int32_t ap;                             // sec-ap-thermistor: Samsung's board thermistor by the SoC
  int32_t battery;                        // power_supply/battery/temp
  int32_t lrp;                            // power_supply/battery/lrp: Samsung's case sensor, by which its charger limits current
  int32_t skin_zone;                      // the hottest of the zones the port's thermal.zone_skin names (a kernel thermal zone that is the case sensor)
  int32_t skin;                           // the case: lrp, else ap, else skin_zone (a node that can be read wins over the zones)
  int8_t  on_power;                       // power_supply/battery/status: 1 Charging, Full or Not charging, 0 Discharging, -1 unknown
} br_thermal_raw;

// Thresholds, tenths of a degree C. skin[k] turns on LIGHT, MODERATE, HEAVY, TRAPPING, SLEEPING for k = 0..4;
// soc[k] and battery[k] turn on HEAVY and TRAPPING. A level stays until its reading is `*_hyst` below its threshold.
// skin_on_power is added to every skin[k] while the phone is on power (raw.on_power 1): a charging phone's case is
// warmer by the charging itself.
// xnuhost's steps: skin_step_from[k] is the case rule's level from which xnuhost takes step k + 1 (default HEAVY,
// TRAPPING, SLEEPING: br_thermal_cap_for); the SoC and battery rules always use that default mapping. step_util[k] is
// the percent of the CPUs' capacity xnuhost's threads may ask for at step k (uclamp.max; 100 = no ceiling).
// One stair of the case temperature's host limits (br_thermal_limits.heat): from `from` (tenths of a degree C) up to the
// next stair, the CPU clusters' clocks are held to clock_pct percent of their top clock, the GPU to KGSL's thermal_pwrlevel
// gpu_level (0 = the top level) and the charging to charge_pct percent of what it was. hostcap.c writes them.
typedef struct { int32_t from; uint8_t clock_pct, gpu_level, charge_pct; } br_thermal_heat_point;

typedef struct {
  int32_t skin[5], skin_hyst;
  int32_t skin_on_power;
  int32_t soc[2], soc_hyst;
  int32_t battery[2], battery_hyst;
  unsigned skin_step_from[3];
  unsigned step_util[4];
  br_thermal_heat_point heat[BR_THERMAL_HEAT_POINTS];   // ascending `from`; the case temperature's host limits
  unsigned nheat;                         // 0: none (the default; a port's thermal.heat sets them)
  int32_t heat_hyst;                      // tenths: a limit is eased only when the case is this far below the temperature that set it
} br_thermal_limits;

typedef struct {
  unsigned level;                         // BR_THERMAL_* (the highest of the three rules)
  unsigned reason;                        // BR_THERMAL_BY_* of the rules at that level
  unsigned skin_level, soc_level, battery_level;      // each rule's own level (its hysteresis follows it)
  unsigned cap;                           // xnuhost's step: the highest of the three rules' steps (limits.skin_step_from, br_thermal_cap_for)
  unsigned util_pct;                      // the step's ceiling on xnuhost's threads, percent of the CPUs' capacity (limits.step_util[cap])
  int32_t heat_temp;                      // the case temperature the host limits follow (heating at once, cooling heat_hyst behind), BR_THERMAL_UNKNOWN when none
  unsigned clock_pct, gpu_level, charge_pct;     // the host limits (limits.heat at heat_temp, or the override file's): 100, 0, 100 = no limit
  br_thermal_raw raw;
} br_thermal_state;

// ---- pure ---------------------------------------------------------------------------------------
void br_thermal_limits_default(br_thermal_limits *l);
// "390,420,440,460,500" into l->skin (and the same for soc, battery with two values). 0, or -1 (l unchanged).
int br_thermal_limits_parse(const char *text, int32_t *out, unsigned count);
// "37:87:0:100,38:78:2:60" (degrees, clock_pct 10..100, gpu_level 0..31, charge_pct 0..100; ascending degrees, at most
// BR_THERMAL_HEAT_POINTS) into out and *count. 0, or -1 (out and count unchanged).
int br_thermal_heat_parse(const char *text, br_thermal_heat_point *out, unsigned *count);
// The next state from a reading and the previous state (NULL: nothing before).
void br_thermal_decide(const br_thermal_limits *l, const br_thermal_raw *raw, const br_thermal_state *prev, br_thermal_state *out);
// xnuhost's default step for a level (the SoC and battery rules' always, the case rule's unless limits.skin_step_from
// says otherwise): 0 none; 1 (HEAVY) the fastest frequency domain left out; 2 (TRAPPING) only the slowest
// P domain and the E cores; 3 (SLEEPING) the E cores only. br_cpu_thermal_mask (bridges.h) turns a step into CPUs.
unsigned br_thermal_cap_for(unsigned level);
const char *br_thermal_level_name(unsigned level);
// Whether a new state is worth a message: a new level or cap at once, otherwise after BR_THERMAL_REPORT_MS.
bool br_thermal_changed(const br_thermal_state *sent, const br_thermal_state *now, uint32_t ms_since_sent);
// The step after the dwell (thermal-cap-dwell-ms, 0: off, today's behaviour): `wanted` is the step the rules decided,
// `applied` the one xnuhost runs under and `ms_applied` how long it has. A raise applies at once (cooling later is never
// wrong); a drop applies only once the applied step has stood dwell_ms, until then `applied` stays. Why: a case that
// rides its threshold under a load that does not end toggles the step every 60-90 s, and each toggle re-places every
// vCPU. Upstream OneiOS (390a436f) measured that on the S24 Ultra; not measured on ours.
unsigned br_thermal_dwell_cap(uint32_t dwell_ms, unsigned applied, uint64_t ms_applied, unsigned wanted);

// ---- sysfs --------------------------------------------------------------------------------------
#define BR_THERMAL_NO_GROUP 4u

typedef struct {
  char path[160];
  char type[24];
  uint8_t group;                          // 0 cpu, 1 gpu, 2 ddr, 3 xo, BR_THERMAL_NO_GROUP (a zone only the case sensor list takes)
  bool    skin;                           // the zone is one of thermal.zone_skin (it may also be in a group)
} br_thermal_zone;

typedef struct {
  char root[128];                         // "" on the phone; a fixture's directory in tests (prefixed to every path)
  char board[160];                        // the board thermistor's node under root, tenths of a degree ("" = none): the port's thermal.case_board
  char charger[160];                      // the charger's case sensor's node, the same: thermal.case_charger
  br_thermal_zone zone[BR_THERMAL_MAX_ZONES];
  unsigned nzone;
} br_thermal_sensors;

// Finds the zones of interest under root/sys/class/thermal: by default cpu-*, cpuss-*, gpuss-*, ddr and xo-therm, else the
// port's thermal.zone_* names. The case sensor's zones (thermal.zone_skin; none by default) are found the same way and
// only count when no case node (thermal.case_charger, thermal.case_board) can be read. 0, or -1 when no sensor of any kind can be read (no zone, no thermistor, no battery temperature).
int br_thermal_find(const char *root, br_thermal_sensors *s);
void br_thermal_read(const br_thermal_sensors *s, br_thermal_raw *raw);

// ---- the session --------------------------------------------------------------------------------
// The session's rules: the defaults, the port file's thermal.* keys (when a port is loaded; a key it leaves out keeps the
// default) and then ONEIOS_THERMAL_SKIN, _SOC, _BATTERY, _SKIN_ON_POWER, _HEAT, which win.
void br_thermal_limits_phone(br_thermal_limits *l);
// The middle step alone: the port's rules over what `l` holds. Nothing changes when no port is loaded.
void br_thermal_limits_from_port(br_thermal_limits *l);
typedef struct {
  const char *root;                       // NULL: the phone's paths
  uint32_t poll_ms;                       // 0: BR_THERMAL_POLL_MS
  const br_thermal_limits *limits;        // NULL: the defaults and ONEIOS_THERMAL_SKIN, _SOC, _BATTERY
  const char *heat_file;                  // the A/B override of the host limits (below); NULL: ASOFT_THERMAL_HEAT_FILE, else /data/session/heat-override
  uint32_t cap_dwell_ms;                  // 0: ONEIOS_THERMAL_CAP_DWELL_MS (0 to 600000), else none; br_thermal_dwell_cap
} br_thermal_options;

typedef void (*br_thermal_fn)(void *ctx, const br_thermal_state *state);
typedef struct br_thermal br_thermal;

// NULL (with a log line) when there is nothing to read. The worker runs from the start: the cap is the host's
// own protection and does not wait for the guest. options NULL: the phone and the environment.
br_thermal *br_thermal_open(const br_thermal_options *options);
// The host limits' override, read at each poll: a file with "CLOCK_PCT GPU_LEVEL CHARGE_PCT" (three unsigned numbers;
// clock 1..100, GPU level 0..31, charging 0..100) replaces the curve's three values while it exists and holds them.
// A missing or malformed file: the curve.
// The last state (read at open, then by the worker).
void br_thermal_get(br_thermal *t, br_thermal_state *out);
// Two listeners: `cap` (xnuhost: runs when the cap, the ceiling or a host limit changed), `report` (the bridge device: on br_thermal_changed). fn runs on
// the worker thread without the bridge's locks. NULL stops that listener.
void br_thermal_on_cap(br_thermal *t, br_thermal_fn fn, void *ctx);
void br_thermal_on_report(br_thermal *t, br_thermal_fn fn, void *ctx);
void br_thermal_close(br_thermal *t);


// ---- the host limits ----------------------------------------------------------------------------
// The host's own limits a session sets while the case is warm, written as root: the CPU clusters' scaling_max_freq,
// the GPU's KGSL thermal_pwrlevel and Samsung's battery siop_level. One UI's SSRM owns these nodes outside a session
// and the fork's return script restores the clocks; br_hostcap_close writes back what br_hostcap_open found.
typedef struct br_hostcap br_hostcap;
br_hostcap *br_hostcap_open(const char *root);            // root NULL: the phone's paths ("" prefix); a fixture's directory in tests
void br_hostcap_apply(br_hostcap *h, const br_thermal_state *state);
void br_hostcap_close(br_hostcap *h);

// ---- the touch boost ------------------------------------------------------------------------------
// What One UI's power HAL does on a touch, which nobody does in a session (system_server is stopped): while a finger
// is on the screen and for hold_ms after the last touch frame, each CPU cluster's scaling_min_freq is held at the
// highest of its frequencies that is at most pct percent of its top; then it goes back to what open found. From a still
// screen the clusters sit at their lowest clock, and iOS's first answer to a touch took 40-115 ms (S25 Ultra,
// 2026-11-17): SpringBoard's system-gesture gate then let a quick swipe through only after its lift, as one with no
// speed, and the page did not turn. The floor never lifts a ceiling: the kernel keeps scaling_min_freq at or below
// scaling_max_freq (hostcap's heat limits). The switch saved One UI's scaling_min_freq and the return writes it back,
// so a session that ends without close leaves nothing behind.
// Thread-safety: kick from any thread (the input reader, at every touch frame); the writes are done by the boost's own
// thread. close joins it and writes back.
typedef struct br_touchboost br_touchboost;
br_touchboost *br_touchboost_open(const char *root, unsigned pct, unsigned hold_ms);   // pct 0, or no policy: NULL
void br_touchboost_kick(br_touchboost *b);                  // NULL: nothing
typedef struct { uint64_t kicks, boosts; uint64_t held_ns; } br_touchboost_stats;
void br_touchboost_stats_get(br_touchboost *b, br_touchboost_stats *out);
void br_touchboost_close(br_touchboost *b);

#endif
