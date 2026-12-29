# Thermal bridge

The phone's temperatures for iOS, a thermal pressure level on iOS's scale, and the step by which xnuhost holds itself
back when the phone is hot. Host end: `thermal.c` and `hostcap.c` (in xnuhost, linked from `libonebridges.a`). Guest end:
`drivers/thermal/OneiOSThermal.cpp` (the registry) and `userland/helpers/oneios-thermal.c` (the notify state).
Channel `OB_CH_THERMAL` (6) of `drivers/bridge/oneios_bridge_proto.h`. `docs/hardware.md` section 7d has the phone's
numbers.

## Why

In a session One UI's system_server is gone, and with it Samsung's case-temperature policy (SSRM). What keeps running
[F, the phone, 2026-11-12]:

- the kernel's thermal zones (`step_wise`) with their trips: the X4 at 90 C (`cpu-1-2-1` -> `cpufreq-cpu7`), the GPU at
  95 C (`gpuss-*` -> the KGSL devfreq), DDR at 90 C, the cores pause at 108-110 C, `xo-therm` at 78/80 C, the PMIC's
  BCL levels;
- LMh in hardware, the vendor daemons `thermal-engine-v2` (its `/vendor/etc/thermal-engine.conf` is empty) and
  `vendor.samsung.hardware.thermal-service`;
- the charger's own limits by the case sensor `lrp` (below).

These caps apply to every Linux thread, so xnuhost's vCPUs, iOS's task threads and the GPU follow them (a KGSL power
constraint asks for the top level the thermal limit allows [inference: KGSL's `_adjust_pwrlevel` clamps a constraint to
`thermal_pwrlevel`; not read in Samsung's source]). Nothing acts on the case temperature any more: the junction trips
are 50-60 C above it. This bridge does, inside xnuhost only.

## Sensors (read only)

| Reading | Node | Note |
|---|---|---|
| cpu | the hottest `cpu-*` / `cpuss-*` zone of `/sys/class/thermal` | millidegrees; a zone that reads -273 C is skipped, and a `cpu-hw-trip*` zone is never one (a trip value: 105 C always on the Galaxy S26 Ultra) |
| gpu | the hottest `gpuss-*` zone | |
| ddr, xo | `ddr`, `xo-therm` | |
| soc | the hottest of cpu, gpu, ddr, with the zone's name | |
| ap (board) | `/sys/class/sec/sec-ap-thermistor/temperature` | tenths; Samsung's board thermistor by the SoC |
| battery | `/sys/class/power_supply/battery/temp` | tenths |
| lrp (case) | `/sys/class/power_supply/battery/lrp` | tenths. Samsung's charger limits current by it from 37-39 C with the screen on and acts again at 46 C (the phone's device tree: `battery,temp_table_LRP_NORMAL` 390/380/380/370, `battery,mix_v2_lrp_cond` 460). Taken as the case temperature [inference]; `ap` when there is no `lrp` |
| skin_zone | the hottest of the thermal zones the port's `thermal.zone_skin` names (none unless a port says so) | millidegrees, as the other zones (an off or broken zone is skipped). For phones whose case sensor is a kernel thermal zone, not a node of the maker's. The case temperature only when neither `lrp` nor `ap` can be read: the order is `lrp`, `ap`, `skin_zone`. A zone may be in a group and a case sensor at once |

Read every 5 s from xnuhost's start (about 40 files), whether or not iOS listens.

## Levels

iOS's levels (`kOSThermalPressureLevel*` of the iPhoneOS SDK's `OSThermalNotification.h`): 0 nominal, 10 light,
20 moderate, 30 heavy, 40 trapping, 50 sleeping. The level is the highest of three rules; each rule keeps its level
until its reading falls a hysteresis below the threshold.

| Rule | light | moderate | heavy | trapping | sleeping | hysteresis | Override (degrees C) |
|---|---|---|---|---|---|---|---|
| case (lrp) | 39 | 42 | 44 | 46 | 50 | 2 | `ONEIOS_THERMAL_SKIN=39,42,44,46,50` |
| case on power | +0 | +0 | +0 | +0 | +0 | | `ASOFT_THERMAL_SKIN_ON_POWER=0` |
| SoC | | | 95 | 105 | | 5 | `ONEIOS_THERMAL_SOC=95,105` |
| battery | | | 45 | 50 | | 2 | `ONEIOS_THERMAL_BATTERY=45,50` |

These are the defaults (measured on the S24 Ultra, SM8650). A phone with rules of its own carries them in its port file
(`thermal.*`, tenths of a degree; `bridges/include/bridges/port.h`): the S25 Ultra's (SM8750) were `limits_for_soc` in this
file until the port file (2026-11-13): case 41, 43, 45, 48, 52 C and each 2 C higher on power, since 2026-11-17 43, 45, 47, 50, 54 C (at 41 C
the 4.47 GHz cores went away in ordinary use and the UI slowed); SoC 105, 115 C (its cpu zones trip passive at
105 C, then 118 and 120 C), since 2026-11-17 18:05 110, 115 C and 3 C back: at the passive trip the kernel holds a core
at 105 C by its clock and the zone reads 105.0 C flat; with heavy there and the clocks free to 44 C, the P vCPUs moved
to the E cores and back 4 times in 4 minutes, a freeze each time (frames per 10 s 499 -> 192-237 while moved). Why the case moved: with 46 C iOS showed "iPhone needs to cool down" on the charger (lrp
46.0-46.4 C) and off it (47.4 C, 3.7 A from the cell), while One UI on the same phone showed nothing at lrp 48.5 C on
the charger. On power is `power_supply/battery/status` Charging, Full or Not charging; Discharging or an unreadable
node adds nothing. xnuhost's log names the rules at the start (`thermal: rules from the port file ...`) and each level line
ends in `, on power` while it applies.

The case thresholds are a guess on Samsung's scale above, not Samsung's own policy (that lived in system_server and is
not readable). Apple's meaning of the names [F, `ProcessInfo.ThermalState` documentation]: serious (heavy here) is
"the system reduces performance", critical (trapping and above) is "the device needs to cool down".

## xnuhost's step

| Level | Step | P vCPUs on (this phone) | E vCPUs on |
|---|---|---|---|
| below heavy | 0 | cpu2-7 | cpu0-1 |
| heavy | 1 | cpu2-6 (without the frequency domain of the highest top clock: the X4) | cpu0-1 |
| trapping | 2 | cpu0-1, 5-6 (the P domain of the lowest top clock, 2.96 GHz, and the E cores) | cpu0-1 |
| sleeping | 3 | cpu0-1 | cpu0-1 |

On the S25 Ultra (SM8750: cpu0-5 at 3.53 GHz, capacity 765, counted as the E cores; cpu6-7 at 4.47 GHz, capacity 1024, the
P cores) the P cores are one frequency domain, so step 1 used to be a no-op there and the case reached 48-52 C before
anything acted (no SSRM in a session). Now step 1 moves the P vCPUs to the E cores (cpu0-5; cpu-pin gives a P vCPU there
the whole mask, not a rank, so Linux spreads them over the cores the E vCPUs hold: 8 vCPUs on 6 cores), and the case
rule's ceilings (`br_thermal_limits.skin_step_from`, `step_util`; the SoC and battery rules keep the table above):

| Case rule level | Step | P vCPUs on | Ceiling on xnuhost's threads |
|---|---|---|---|
| below heavy (47 C, 49 on power) | 0 | cpu6-7 | none |
| heavy | 1 | cpu0-5 | none |
| trapping (50 C, 52 on power) | 2 | cpu0-5 | 70% of the cores' capacity (uclamp.max 535) |
| sleeping (54 C, 56 on power) | 3 | cpu0-5 | 50% (382) |

Until 2026-11-17 18:05 each step came one level earlier (step 1 at moderate, 45 C / 47 on power), before 17:30 two. The
host limits (below) hold the clocks from 44 C, and at moderate on power (47.5 C, session 17:57) they already held the P
cores at 2.84 GHz: moving those two vCPUs onto the E vCPUs' cores then only cost speed.

The ceiling is `uclamp.max` on each xnuhost thread (`br_cpu_util_max`, set where `place` sets the affinity, so the
epoch bump reaches the iOS task threads too): the percentage of the capacity of the fastest core in the thread's mask
(`br_cpu_util_ceiling`). Linux's governor cannot ask for more clock than the ceiling allows; WALT on the S25 passes
utilisation through the run queue's uclamp clamps [to be measured on the phone]. A floor from the guest's frequency
hints (`br_cpu_request`) is lowered to the ceiling, or Linux refuses it. Once a step has clamped, threads are lifted back
to 1024 when the step ends. Ceilings of 100 (the defaults, the S24) set nothing.

`br_cpu_thermal_mask` (`cpu/topology.c`) works from the topology, not from these numbers. xnuhost's `thermal_step`
(`main.c`) narrows the vCPU threads' affinity and bumps an epoch, and `xh_thread_run` (`task.c`) places each iOS thread
again at its next run.

**Fixed 2026-11-13 (hang):** until then the P vCPUs at step 2 ran on cpu5-6 only (`thermal: step 2 (trapping): P vCPUs
on host CPUs 0x60` on the phone, 2026-11-13 10:4x): `br_cpu_plan_cap` intersected the step's CPUs with the vCPU's own
kind and lost the E cores the step adds, and cpu-pin then put the six P vCPUs three to a core (`rank % 2`), each with
the iOS threads it runs, while the E cores carried only the two E vCPUs. A vCPU preempted on its core while it holds a
kernel lock holds up every vCPU spinning on it; in that session interrupts took up to 953 ms, system calls 639 ms and
faults 399 ms, and the display got 10 frames in 30 s [inference: the step is one of several loads there, with the
keyboard's and Spotlight's CPU, backboardd's GPU memory and the host's low memory; not measured apart]. Now
`br_cpu_plan_cap` keeps the step's CPUs of the other kind (P vCPUs at step 2 on `0x63`, as the table says), and
`br_cpu_pin_mask` pins a vCPU to one core only while every vCPU of its kind has a core of the mask to itself; with more
vCPUs than cores (steps 1-3: six P vCPUs on five, four or two cores) the vCPUs get the whole mask and Linux spreads them.
The cores each step allows are the same as before, so the heat the step holds back is the same: what changes is that no
core runs three vCPUs while another of the step's cores idles. Step 0 is unchanged (one P vCPU per P core). The log
line names the P vCPUs' mask (`0x63` at step 2 now). Tests: `make test` here (64 checks; the plan at steps 2 and 3, the
pin at steps 0-2). Not run on the phone. The step changes only xnuhost's own threads and its tasks': they end with the session, nothing outside
the process is written, so a SIGKILL leaves nothing to restore. (The host limits below do write sysfs nodes.)
`ONEIOS_THERMAL_CAP=0` in xnuhost's environment: the level is still sent to iOS, the step stays 0.

Log lines (xnuhost's log): `thermal: on: 29 zones; case 31.9 C (lrp), SoC 37.4 C (cpu-2-1-1), battery 29.2 C; nominal;
read every 5000 ms`, then `thermal: heavy (was moderate; by case): ...` at each new level and `thermal: step 1 (heavy): P
vCPUs on host CPUs 0x7c` at each new step.

## The step's dwell (`thermal-cap-dwell-ms`, opt-in)

A case that rides its threshold under a load that does not end toggles xnuhost's step: in at the threshold (the vCPUs
are pinned to fewer cores and the temperature drops), out under the hysteresis, the load crowds back and the case is at
the threshold again, and each toggle re-places every vCPU (`thermal_step`). Upstream OneiOS measured this on the S24
Ultra (periods of 60-90 s, commit 390a436f). `thermal-cap-dwell-ms=MS` (0 to 600000; also the environment variable
`ONEIOS_THERMAL_CAP_DWELL_MS`; default 0 = none, exactly the behaviour without it) holds the step the cap listener last
got until it has stood MS milliseconds: a raise applies at once, a drop waits (`br_thermal_dwell_cap`). The held step
keeps its own ceiling (`util_pct` of that step). iOS still sees every level at once (the report listener and the
level are not held), and the host limits (clock, GPU level, charging) still follow the case temperature; only the
step is held. With `ONEIOS_THERMAL_CAP=0` there is no step and the dwell does nothing. The open line names it
(`; the step's dwell N ms (thermal-cap-dwell-ms)`). Not measured on our phones: compare the number of
`thermal: step` lines in a long run with and without it (120000 to 180000 is a start at the 5 s poll). Tests:
`br_thermal_dwell_cap`'s two cases and the worker with and without a dwell (`test_thermal.c`).

## Host limits (SM8750)

The step above only holds back xnuhost's own threads. Other processes on the shared cluster (the display helper, kernel
threads, shell loops) still lift its clock, and a ceiling from `uclamp.max` did not hold the clock down. One UI's SSRM
does that for the whole phone, and in a session it is gone. [F, the phone, 2026-11-14]: One UI itself holds the
clusters at 3072000/3840000 kHz and the GPU at KGSL `thermal_pwrlevel` 2-3 at a case temperature (`lrp`) of 41.5 C, and
at 2400000/2438400 kHz and level 14 at 48 C, with `siop_level` 80. In a session nothing did: the phone drew 5.6-6.8 W
while the user typed or a list scrolled, and the case went to 46-50 C.

So on a phone whose port file has a `thermal.heat` table (the S25 Ultra's, SM8750) xnuhost sets the host's own limits by the
case temperature, as root, in `hostcap.c` (the one file here that writes; the GPU's folder is the port's `gpu.sysfs`, the
charging limit's node `battery.charge_limit`):

| Case from (C) | CPU clock, percent of each cluster's top | GPU `thermal_pwrlevel` | Charging, percent of `siop_level` |
|---|---|---|---|
| 38 | 100 | 0 | 60 |
| 39 | 100 | 0 | 40 |
| 40 | 100 | 0 | 20 |
| 41 | 100 | 0 | 10 |
| 42 | 100 | 0 | 0 |
| 44 | 93 | 1 | 0 |
| 45 | 85 | 3 | 0 |
| 46 | 75 | 5 | 0 |
| 47 | 65 | 8 | 0 |
| 48 | 57 | 10 | 0 |
| 49 | 51 | 12 | 0 |

Below 38 C there is no limit; the clocks are free up to 44 C, only charging is cut (since 2026-11-17 17:30: the user
wants full speed until the case is near its limit). The second table followed One UI's own line (93 % at 41 C, 87 % and
level 2 at 42 C, 68 % at 46 C: One UI's two caps of 3072000 and 2400000 of 3532800 kHz, at 41.5 and 48 C there) and still
slowed the UI as it warmed. The first table
(2026-11-14: 87 % at 37 C down to 33 % and level 10 at 44 C) held the case near 42 C under scrolling but halved the frame
rate from 39 C, where ordinary use sits; the user found it too slow when warm (2026-11-17). The temperature the table follows rises with the case at once and
falls 0.5 C behind it (`heat_hyst`): a limit is eased only when the case is 0.5 C below the temperature that set it. A
missing case reading keeps the last. `br_thermal_state` has `heat_temp` and the three values (100, 0, 100 = no limit); the
`cap` listener runs when the cap, the ceiling or one of them changed. xnuhost's `thermal_step` writes the host limits
at every call but moves the vCPU threads only when the cap or the ceiling changed. The SM8750 rules above are unchanged.

The nodes, found at open (a missing one is left out):

| Limit | Node | Written value |
|---|---|---|
| CPU clock | each `/sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq` (up to 8) | the highest of `scaling_available_frequencies` that is at most `cpuinfo_max_freq` x percent, never below the lowest; at 100 % the value found at open. Without the list: `cpuinfo_min_freq` and `cpuinfo_max_freq` |
| GPU | `/sys/class/kgsl/kgsl-3d0/thermal_pwrlevel` | the table's level, at most `num_pwrlevels` - 1; 0 is the top clock |
| Charging | `/sys/class/power_supply/battery/siop_level` | the table's percent, never above the value found at open; at 100 % that value |

Outside a session One UI's SSRM owns all three. A node is written only when its value differs from what hostcap last
wrote, so a value set by someone else stays until the table changes. A failed write is logged once per node. The log
(level 1): `thermal: host limits: on: policy0 up to 3532800 kHz (16 steps), ...` at the start, `thermal: host limits:
case 39.2 C: CPU clocks at most 68% (policy0 2400000, policy6 ... kHz), GPU level 4, charging 40%` at each change.

**What close restores:** at a normal stop `br_hostcap_close` (after the worker stopped) writes the values found at open
back to every node it changed. After a SIGKILL of xnuhost nothing does: the fork's return script restores the clocks, and
One UI's SSRM rewrites `thermal_pwrlevel` and `siop_level` [I: seen rewriting both within minutes of a return on
2026-11-14].

Environment (xnuhost's):

- `ASOFT_THERMAL_HEAT=0` (or `off`) removes the table. `ASOFT_THERMAL_HEAT=37:87:0:100,38:78:2:60,...` replaces it:
  degrees (one decimal allowed), clock percent 10..100, GPU level 0..31, charging percent 0..100; ascending degrees, at
  most 12 points. A bad value logs one line and keeps the phone's table.
- `ONEIOS_THERMAL_CAP=0` also gives no host limit (100, 0, 100), with the step and the ceiling.
- The A/B override for measurements: each poll, if the file `ASOFT_THERMAL_HEAT_FILE` (default
  `/data/session/heat-override`) exists and holds `CLOCK_PCT GPU_LEVEL CHARGE_PCT` (three unsigned numbers; clock 1..100,
  GPU level 0..31, charging 0..100), those three replace the table's for that poll. `heat_temp` stays the table's.
  Level 1 log line when the override starts, changes or ends. A missing or malformed file: the table.
  `echo "73 5 0" > /data/session/heat-override` to try the 45 C stair; delete the file to end it.

`thermalctl` prints the table and the current stair; it writes no node.

## Messages

`OB_THERMAL_QUERY` (guest, no payload) -> `OB_THERMAL_STATE` (`struct ob_thermal_state`: level, reason bits, the step,
eight readings in tenths of a degree), then a new one at once for a new level or step and every 30 s otherwise. A guest
reset stops the reports; the reads go on.

## Tests

`make -C runtime/bridges/thermal test` (Linux; on a Mac in the container: `runtime/host-tests.sh`, part `bridges`): the
limits parser, each rule and its hysteresis, the steps' CPUs and pins on the S24 Ultra's and S25 Ultra's topologies and on a
one-kind host, the steps' ceilings (S25 limits), the
sysfs reader on a fake tree (an off zone, no `lrp`, each battery status), the case sensor as a thermal zone (`thermal.zone_skin`:
one zone, several, a node that wins over the zones, no zone, a bad reading), the case rule on power, the worker's two
listeners, the host limits' curve (each stair, heating at once, cooling behind, a missing reading, no table), its
environment parser, the override file through the worker, the listener on a clock change at the same cap, and `hostcap.c`
on a fake sysfs (the S25's frequency tables, no rewrite when unchanged, charging never above the open value, close,
missing nodes). 889 checks. `thermalctl` on the phone decides with the session's rules (`br_thermal_limits_phone`), a
fixture (`ONEIOS_THERMAL_ROOT`) with the defaults.

## On the phone

`bin/thermalctl` (static, read only; as root, One UI up or in a session):

```
thermalctl                  # the zones found, one reading, the level, and each step's CPUs
thermalctl watch -i 10 -n 90
#   a line every 10 s for 15 minutes:
# time cpu gpu ddr xo ap battery lrp (C) level step | MHz cpu0 cpu2 cpu5 cpu7 (cpu7 max) gpu gpu% | battery mA mV | CPU% phone xnuhost session
thermalctl top -i 10        # in a session: xnuhost's busiest threads and the busiest processes of its namespace
```

"CPU% phone" is all eight cores (800 = all busy), "xnuhost" its own threads, "session" every process in xnuhost's mount
namespace (iOS's processes). "battery mA" is `current_now` as the phone gives it: on USB power it is the battery's net
current, not the phone's draw.
