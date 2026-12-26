# runtime/bridges/brightness: the panel's backlight and the light sensor

Owner: fable-brightness. The iOS side: `drivers/brightness/`. The phone's facts: `docs/hardware.md` section 7a.

iOS's brightness (Control Center, Settings, the dim before the display sleeps, auto-brightness) arrives as one
message on the bridge channel (`OB_CH_BRIGHTNESS`, `drivers/bridge/oneios_bridge_proto.h`); this bridge writes the
panel. The phone's light sensor goes the other way.

**Never run on the phone.** Host tests pass; the first run is `brightctl` below.

`brightctl inspect` is a *passive*, read-only sysfs probe and may run while One UI is up (it opens nodes
`O_RDONLY`, never calls the bridge, and touches neither the touch IC nor ALS). The historical `brightctl info`
**is not passive**: it calls `Bright::open`, which can write an initial brightness when sysfs reads zero.
A zero reading on a lit panel is unverified and unsafe for active testing. The fake-sysfs regression test
`test_inspect.rs` (`cargo test -p onebridges --test brightness_inspect`) checks node selection, the zero-brightness
warning, and that no file changes.

```sh
cd runtime
cargo test -p onebridges brightness::   # 7 tests (the C's 81 checks): the curve, the fade, the sensor's events, a
                                        # session and the touch IC on a fake sysfs, the guest's header numbers
cargo test -p onebridges --test brightness_inspect   # inspect is read only
./build.sh STAGE                        # STAGE/bin/brightctl for the phone, static (with every other runtime binary)
```

The bridge is Rust (`mod.rs`, `session.rs`, `brightctl.rs`, `tests.rs`, `test_inspect.rs`), a port of the C
`brightness.c`, `brightctl.c`, `test_brightness.c` and `test_inspect.sh` (2026-11-23).

## The route to the panel, and why

**The backlight class device, written as root**: `/sys/class/backlight/panel/brightness` (Samsung's name for the
panel's device; `panel0-backlight`, Qualcomm's name, is tried next, then any device there).

| Route | Verdict |
|---|---|
| Backlight sysfs node as root | **Chosen.** It is the kernel's own interface to the panel driver, under every other route. It needs no process: not system_server (gone in a session), not surfaceflinger or the composer (the return restarts both), no binder. A write is one `pwrite` from xnuhost, so nothing lives outside the session's cgroup and SIGKILL leaves nothing behind but the last level. |
| `SurfaceControl.setDisplayBrightness` from the display helper's dex | Not used. It ends in the composer HAL's `setDisplayBrightness`, which is the path AOSP's display manager uses; on One UI the level is written by system_server through Samsung's lights HAL, so the composer path is unproven on this phone [I]. It would also put brightness in another process (the helper runs outside xnuhost's namespace) with a socket between, and tie it to hidden framework methods on Android 17. |
| Lights HAL (`ILights`, binder) | Not used. A binder client without Android's libraries is what `bt/` had to write for one HAL; the HAL only writes the same sysfs node. |

What is not known until `brightctl info` runs on the phone: the device's name and `max_brightness`. Nothing is
assumed: the node is found and its range is read at open.

## The two backends (hw-backend-backlight, 2026-11-15)

`hw-backend=samsung|treble` or `hw-backend-backlight=...` (`hw/hw_backend.rs`, `docs/hardware.md` 7e) picks the
form; `brightness::Options.backend` forces one (the tests). The open logs `hw: backlight: backend X (why)`.

| | samsung (the default, unchanged) | treble |
|---|---|---|
| Panel | `panel`, then `panel0-backlight`, then the class folder listed | the first of `panel0-backlight`, `panel1-backlight`, `backlight`, `lcd-backlight`, `panel`, then extra standard Treble/SoC names (`mt6370_pmu_bled`, `sprd_backlight`, `qcom-wled`, `soc:qcom,dsi-display-primary`, `amdgpu_bl0`), then AOSP's `/sys/class/leds/lcd-backlight` (`docs/treble.md`): named files only, no folder listed |
| Range | Samsung's doubled ranges (510, 51000) end at the manual maximum | `max_brightness` whole (`ONEIOS_BRIGHT_MAX` caps it) |
| Touch IC power | `sec_touchscreen`'s `tsp*/enabled`, asleep with iOS's display | left alone: no vendor-neutral node (`brightness: touch: treble: no vendor-neutral power node ...`) |
| Light sensor | evdev `als_rear` | not yet: the vendor-neutral one is the sensors HAL (an FMQ). One line; with `hw-backend-fallback=1` the samsung lookup |

No treble name there: one line, `hw: backlight: treble: missing: no backlight class device ... under DIR; the bridge
stays off (hw-backend-fallback=0)` and `Bright::open` returns `None` (iOS gets no backlight service's level from us),
or with `hw-backend-fallback=1` the whole samsung form. Both write the same node the same way, restore One UI's value
at the close and grab nothing. Tests: `tests.rs`'s `treble` (both backends on one fake sysfs, a phone
with another name, the fallback, the process's setting), and the stand-in phone (`tools/oneios-tool/tests/phone/
hw-backend.sh`: `brightctl info` and `levels` with `ONEIOS_HW_BACKEND=treble`).

## The curve

- The channel's level is 0..65535. A level from iOS's `brightness` property is the slider's position (perceived):
  it is **squared**, as on the Mi A3 (`laurel_level_for`: half the slider is a quarter of the light). A level
  from `brightness-nits` is a fraction of the light and is taken as it is.
- The result is spread over `floor..ceiling` of the node. Floor 1: level 0 is the dimmest setting, **never 0**. iOS
  may send 0 with its display on (the phone, 2026-11-13: brightness-nits 0; `drivers/brightness` no longer passes
  nits of 0 or less on) and sets the floor at a display off; an OLED panel is dark then, and a killed session cannot
  leave the panel off for the return's screen.
- Ceiling: `max_brightness`, except that 510 and 51000 are halved. Samsung's node carries the high-brightness
  levels above the manual range on some panels (2 x 255, 2 x 25500); those stay One UI's [I: the rule is from
  Samsung's older trees, not read on this phone]. `ONEIOS_BRIGHT_MAX` sets the ceiling by hand; on a
  Galaxy S26 Ultra the host table (`docs/hardware.md` 7h) sets it to 2300, One UI's manual top there, unless it is set
  (xnuhost and `brightctl` alike; `ONEIOS_HOST_DEVICE=none` turns that off).
- Fades (`FadePeriod`): the worker walks the level in 16 ms steps. `Bright::set` never waits for the panel.
- iOS is told the top is 500 nits (`ONEIOS_BRIGHT_NITS`) [I]; it uses the number for its own model only.

## Start and restore

`Bright::open` reads One UI's value; `Bright::shutdown` (xnuhost's SIGTERM path) writes it back and takes at
most 300 ms. It always writes it, even when the bridge's own last write was that value: the node may have been set
outside the bridge during the session (`oneios-tool phone backlight set N`); until 2026-11-14 the close skipped it
then, and only the fork's return (`control/base/backlight`) put One UI's value back. After a SIGKILL the panel keeps iOS's last level, at least the floor; One UI's system_server sets
its own level when it starts again.

**One UI's value 0** (seen on the phone, 2026-11-11: the switch leaves the panel blank, `One UI left 0`). iOS
takes the level it finds as its own, so it started at the dimmest setting. Now the bridge lights the panel at
open to the middle of the slider (`ONEIOS_BRIGHT_START` percent, default 50: a quarter of the light) and tells
iOS that level. The close then writes that value, not 0, so the return's screen has a lit panel.

## The touch IC follows the display

Found on the phone (2026-11-11): when iOS's level goes to 0 (the lock screen's idle timeout) Samsung's touch IC
is off (`/sys/class/sec/tsp/enabled` 0) and stays off when the level rises: touch is dead for the rest of the
session, the keys work. One UI's input HAL tells the IC about every panel power change; nothing in a session
did. A plain `1` does nothing. What works (the parent, on the phone; the fork's `guest_start.sh` and
`oneos_switch.sh` write the same): `<display state>,<event>` with state 2 on / 1 off and event 0 early / 1 late.

**Since 2026-11-14 (fix-brightness-touch) the IC follows iOS's display power, not the level.** Before, a level of 0
put the IC to sleep; on the phone (2026-11-13 +4805) iOS sent `brightness-nits` 0 right after 27496 with its
display on, the IC slept, and touch stayed dead (the last touch at +4804) until it was woken by hand. Now the
display's power comes from iOS's framebuffer: backboardd's `IOMobileFramebufferRequestPowerChange` (hosted `0069`,
`drivers/brightness` `oneios_display_power_request`, the channel's `OB_BRIGHT_POWER`), and a power-key press from
xnuhost's evdev reader. The panel's worker writes:

| When | Writes, in order |
|---|---|
| the bridge opens | (the backlight, only if One UI left 0), `2,0`, `2,1` |
| a level of 0 (any source), the display on | the backlight's floor only: the IC stays awake |
| iOS's display off (`Bright::display(false, _)`) | `1,0`, `1,1`, then the backlight's floor; the level is kept |
| iOS's display on (every time, also a repeat) | the level from before the off (when nothing set another), then `2,0`, `2,1` |
| a power-key press (`Bright::key`) | `2,0`, `2,1`, whatever the IC is believed to be (an off that follows sleeps it again) |
| the bridge closes (SIGTERM) | One UI's value, `2,0`, `2,1` |

Host-tested (`cargo test -p onebridges brightness::`: 7 tests, the C's 81 checks): nits 0 with the display on (no sleep), a fade to 0 (no sleep), a display off
and on (sleep, then the level back and the wake), a repeated on (wake again), a power-key press after an off (wake),
a level set while off, the close after an off (One UI's value and the IC on). `runtime/bridges/tests` checks the
channel's `OB_BRIGHT_POWER`. Not run on the phone; whether backboardd calls `RequestPowerChange` at the lock in
this guest is what the next boot's `ONEIOS BACKLIGHT: display off: backboardd[N] asked its framebuffer` says.

- Which nodes: every `/sys/class/sec/tsp*/enabled` whose `input/name` is `sec_touchscreen`. Never the touchpad's,
  whatever the folder is called; nothing under `/sys/power`. The pen's only as below.
- **The S Pen's IC (2026-11-22).** With `ONEIOS_PEN_IC=1` (xnuhost sets it when it gives iOS the host's pen, `pen=auto`;
  options `pen_ic`) the bridge also takes `/sys/class/sec/sec_epen/enabled`, Samsung's Wacom driver's node of the same
  sec input class (its device tree sets `sec,enable_sysinput_enabled`, so it takes the same `<state>,<event>`: `2,1` runs
  `wacom_enable`, `1,0` `wacom_disable`, which leaves the IC in its screen-off survey mode with no positions;
  `docs/hardware.md` 7f). Taken only when the folder is `sec_epen` and, if it has an `input/` link, that names
  `sec_e-pen`. It gets the touch IC's writes, in the same order and at the same times (open, display off and on,
  power key, close). Log: `brightness: pen: the S Pen's IC (PATH) woken (2,0 then 2,1); it sleeps and wakes with the touch
  IC`, or `brightness: pen: no writable .../sec_epen/enabled of sec_e-pen: ... left alone`. Without `ONEIOS_PEN_IC=1` the
  pen's node is never written (pen=off is no change for One UI's pen). Host-tested (`tests.rs` `touch`); not run on the phone
  yet. No such node: one log line, the panel
  works as before. A write that fails is logged (the first three) and nothing else changes.
- The backlight itself is still never 0 (level 0 is the lowest setting, also for a display off), so "after the
  backlight is not 0" holds for every wake.
- If iOS never asks its framebuffer for an off (the hook sees no request), the IC is simply never put to sleep: an
  awake IC with the panel at its floor costs a little power and nothing else.
- **After a SIGKILL of xnuhost nothing here runs.** The IC keeps its last state, asleep if iOS's display slept.
  It is woken by One UI's side: the return restarts the framework, and its input HAL writes `2,0`, `2,1` when
  the display comes on [I: that is the sequence this copies; not checked after a killed session]. The fork's
  return scripts do not write the node themselves.
- `ONEIOS_TSP_OFF=0` (or `touch-sleep=0` in the image's `xnuhost.conf`, which sets it): the IC is never put to sleep
  (only the wakes are written), not even for iOS's display off.
- `ONEIOS_BRIGHTNESS_HOLD_OFF=1` (opt-in, 2026-11-29; off by default and on the S24 Ultra): a level iOS sets while its
  display is off is held for the display on instead of written (a 0 after it dropped). From Clysmic590/OneIOS-s25plus
  `ddb13693`. Tests: `tests.rs` `hold_off`, `hold_off_env`; the default's behaviour stays in `touch`.
- A failed panel write is logged, always: `brightness: panel write NODE <- VALUE: WHY`, at the first failure and every
  64th after it (a fade writes every 16 ms); a write that works ends the run (`session.rs` `panel_write_tests`).
- `brightctl` does not touch the IC.

## The light sensor

`als_rear`, an evdev device (`/dev/input/event9` on the owner's phone; found by name). It is a Sensortek STK6D2x
on I2C, Samsung's rear flicker sensor (`drivers/optics/stk6d2x_sec.c`). Opened read-only and never grabbed.

- It sends nothing until it is turned on: `1` to `/sys/class/input/eventN/device/enable`. The bridge does that
  if it was off and writes `0` at close. The camera HAL uses the same file; if the reports stop for 3 s the
  bridge turns it on again.
- A report: `REL_RY` clear, `REL_X` infrared, `REL_RX` UV, each the channel's average divided by its gain, + 1;
  then the gains on `EV_ABS`; `EV_SYN`.
- Lux = clear counts x `ONEIOS_ALS_SCALE` millilux (default 1000). **Not calibrated**: the driver has no lux for
  this mode. To calibrate: `brightctl als` in two known lights (a lux meter app on another phone beside it),
  divide.
- Sent to the guest when it changes by a tenth (or 1 lux), at most 5 a second, and every 2 s.
- **It looks out of the back of the phone.** Face up on a table it reads darkness and iOS's auto-brightness
  would dim the screen. The front sensor is on the sensor hub (SSC, behind the sensors HAL): not bridged.

## Into xnuhost

Done in `runtime/xnuhost/src/session/bridges.rs`: `Bright::open(&brightness::Options::from_env())` beside the haptic's open,
`brightness` in `BridgeConfig`, `Bright::shutdown` at the stop. `devices/bridge_dev.rs` serves the channel: the hello's bit,
`OB_BRIGHT_QUERY` -> `OB_BRIGHT_STATE`, `OB_BRIGHT_SET`, and `OB_BRIGHT_ALS` to the guest.

It grabs no input device, has no realtime thread, writes nothing under `/sys/power`, starts no process.

Needed in the session's namespace (oneos): `/sys/class/sec/tsp*/enabled` writable, `/sys/class/backlight/` writable, `/sys/class/input/` writable for the
sensor's `enable`, `/dev/input/event*` as today.

## The phone test: `brightctl`

As root, One UI running. Nothing is installed; the panel's value is restored at the end and on Ctrl-C.

```sh
runtime/build.sh STAGE        # or the one tool: runtime/bridges/README.md
adb -s R5CX315X6FT push STAGE/bin/brightctl /data/local/tmp/brightctl
adb -s R5CX315X6FT shell su -c 'chmod 0755 /data/local/tmp/brightctl'

# 1. What is there: the node, its range, One UI's value, the light sensor
adb -s R5CX315X6FT shell su -c '/data/local/tmp/brightctl info'

# 2. The panel: slider 5, 25, 50, 75, 100, 10 percent, 2 s each, then One UI's value again
adb -s R5CX315X6FT shell su -c '/data/local/tmp/brightctl levels'

# 3. The light sensor, live for 15 s: cover the back of the phone, then point it at a lamp
adb -s R5CX315X6FT shell su -c '/data/local/tmp/brightctl als 15'

# the raw facts, for docs/hardware.md
adb -s R5CX315X6FT shell su -c 'ls -l /sys/class/backlight/; for d in /sys/class/backlight/*; do echo $d $(cat $d/max_brightness) $(cat $d/brightness); done; getevent -pl /dev/input/event9; ls /sys/class/input/event9/device/'

# clean up
adb -s R5CX315X6FT shell su -c 'rm /data/local/tmp/brightctl'
```

What to see: in `levels` the screen steps from very dim to full and back to dim, each with a short fade, and
ends where it was. In `als` a line whenever the light changes (and every 2 s), `clear` near 0 with the back
covered and rising under a lamp. Send back the whole output of each.

Variants: `brightctl levels --ms 1000 1 50 100`; `ONEIOS_BRIGHT_MAX=N` (the ceiling, if full is not as bright as
One UI's slider at its top, or brighter); `ONEIOS_ALS_SCALE=N`.

Turn One UI's adaptive brightness off for the `levels` test, or system_server may write the node between steps.

## Only a session can show

- That CoreBrightness takes the service, and what iOS 27 sends (`drivers/brightness/README.md`).
- That the node is writable in the session's namespace and for xnuhost's SELinux context.
- Whether the squared curve feels right against iOS's slider, and the fades look smooth at 16 ms steps.
- That nothing else writes the node while system_server is gone (the composer, a vendor service).
