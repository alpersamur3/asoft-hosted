# runtime/bridges/battery: the phone's battery for iOS

The iOS side: `drivers/battery/`. The mapping table: `docs/hardware.md` section 7c.

iOS's battery UI comes from `powerd`, which reads an `IOPMPowerSource`. This bridge reads Android's `power_supply`
class and tells the guest what it finds. It writes nothing to the phone.

**One phone session** (2026-11-12 23:45, on the charger): `battery: on: /sys/class/power_supply, status "Full", 100%,
plugged in; read every 3000 ms while iOS listens` at +0.2 s, and iOS played a "plugged in" sound before its lock
screen (`drivers/battery/README.md`, "The charging chime"). The nodes were also read on the phone by hand
(`docs/hardware.md` 7c) and are a test case here; `batteryctl` below has not run there.

```sh
cd runtime
cargo test -p onebridges battery::  # 11 tests (the C's 96 checks, every one ported): the sysfs parse, the mapping, the
                                    # change test, sessions on a fake sysfs (one on the charger), and the base S25's tree
                                    # (max77775 gauge + cps4038 `wireless`, microamps, battery_cycle)
ONEIOS_BATTERY_DIR=DIR cargo run -p onebridges --bin batteryctl   # on the PC, against a folder laid out as the class
./build.sh STAGE                    # STAGE/bin/batteryctl for the phone, static (with every other runtime binary)
```

The bridge is Rust (`mod.rs`, `session.rs`, `batteryctl.rs`, `tests.rs`), a port of the C `battery.c`, `batteryctl.c`
and `test_battery.c` (2026-11-23); the phone lines quoted here are the C build's, with the same text.

## What it reads

`/sys/class/power_supply/battery/{capacity,status,present,temp,voltage_now,current_now,charge_full,charge_full_design,cycle_count or battery_cycle}`,
and `online` in each of `usb`, `ac`, `wireless`, `pogo`. `capacity` is the only node it cannot do without. `otg` and
vendor charger nodes are left out on purpose: a device on the port draws power from the phone.

Units are normalized, because drivers disagree. On the owner's phone (2026-11-11, on USB at Full) `voltage_now` is µV, `charge_full` is µAh and `cycle_count` is empty, so `battery_cycle` is used; `current_now` read 74, which does not settle its unit:

- `voltage_now`: >= 100000 is µV, otherwise mV.
- `current_now`: >= 20000 is µA and from then on the supply stays in µA; below that it is mA. The sign comes
  from `status` (Charging is +, Discharging is -), since drivers differ; other statuses keep the node's own sign.
- `charge_full`, `charge_full_design`: >= 100000 is µAh, otherwise mAh. Neither there: 5000 mAh.
- The level is `capacity`; `charge_counter` is not used. Remaining mAh is `charge_full` x level.

## The two backends (hw-backend-battery, 2026-11-15)

`hw-backend=samsung|treble` or `hw-backend-battery=...` (`hw/hw_backend.rs`, `docs/hardware.md` 7e);
`br_battery_options.backend` forces one (tests), `br_battery_backend()` says which runs. The open logs
`hw: battery: backend X (why)`.

- **samsung** (the default): the nodes above, unchanged.
- **treble**: the health HAL, `android.hardware.health.IHealth/default`, asked for by name from servicemanager on
  `/dev/binder` (`hal/`: the binder layer the Wi-Fi supplicant's client uses too, no Android library), its descriptor checked and
  its version logged. Each read is one `getHealthInfo()` (code 12 of the frozen `IHealth.aidl`) and its
  `HealthInfo` (`hal_health_decode`: the fields up to `batteryFullChargeDesignCapacityUah`; an older HAL's shorter
  parcelable leaves the rest 0, a newer one's extra fields are skipped) becomes what the nodes would have said
  (`br_battery_from_health`): the level, the status's text, present, tenths of a degree, mV, µA (the unit fixed),
  µAh, the cycles, plugged = any of `chargerAc/Usb/Wireless/DockOnline`. The same mapping, change rule and worker
  follow. Read only, as before: `update()` and the callbacks are never called.
- Not registered (or SELinux denies the lookup): `hw: battery: treble: missing:
  android.hardware.health.IHealth/default (no service: ...); the bridge stays off (hw-backend-fallback=0)`, or with
  `hw-backend-fallback=1` the standard `battery` node first and then generic Treble `power_supply` discovery
  (`read_raw_treble` / `hw::treble::discover_power_supplies`: discovers `type == "Battery"` gauges such as `mtk-gauge`
  or `maxfg` and charger `type` supplies while excluding `otg`, `reverse`, `boost`, and `dc`; `docs/treble.md`). A HAL
  that dies during the session: the read fails, iOS keeps the last level, one error line (`battery: the health HAL's
  getHealthInfo failed ...`).

`batteryctl` takes `ONEIOS_HW_BACKEND`, `ONEIOS_HW_BACKEND_BATTERY`, `ONEIOS_HW_FALLBACK`, and off the phone
`ONEIOS_BATTERY_DIR` (the class folder) and `ONEIOS_BINDER`; it prints `backend: samsung|treble`. Tests:
`tests.rs` `health` (the parcel both ways, an older HAL's, a bad one, the mapping), `tests/hal_binder.rs`
(the bridge against a fake servicemanager and health HAL on a real binder driver: a read, a change, the HAL's death,
not registered, the fallback; `cargo test -p onebridges --test hal_binder`), and the stand-in phone (`tools/oneios-tool/tests/phone/
hw-backend.sh`: `batteryctl` on the S24's nodes and through the fake health HAL, on a phone with only the HAL).
[I] until run on a phone: the code of `getHealthInfo` and the field order are AOSP's frozen AIDL; the open's
descriptor check refuses any other object.

## When it reports

One worker thread, SCHED_OTHER, which sleeps until the guest's first query and every 3 s reads the nodes. The query
is answered with a fresh reading (the guest publishes it before its service registers) and counts as sent: the same
state is never reported again, so the start is never a change. A change
of level, charging state, power or presence goes to the guest at once; temperature, voltage, current and the time
estimate go at most every 30 s. A failed read logs once and keeps the last value. Only reads, so a killed session
leaves nothing behind.

Environment (xnuhost's): `ONEIOS_BATTERY_SUPPLIES=usb,ac,...`, `ONEIOS_BATTERY_MAH=N` (rated capacity),
`ONEIOS_BATTERY_CURRENT_UNIT=u|m` (fixes the unit).

## Into xnuhost

Done in `runtime/xnuhost/src/session/bridges.rs`: `Battery::open(&battery::Options::from_env())`, `battery` in
`BridgeConfig`; read only, so the stop (`Bridges::close`) has nothing to put back. `devices/bridge_dev.rs` serves
`OB_CH_BATTERY`: the hello's bit, `OB_BATTERY_QUERY` -> `OB_BATTERY_STATE`, then changes until a reset.

Needed in the session's namespace: `/sys/class/power_supply/` readable. It grabs no input device, has no realtime
thread, writes nothing under `/sys/power`, starts no process.

## On the phone

As root, One UI running. Reads only.

```sh
runtime/build.sh STAGE        # or the one tool: runtime/bridges/README.md
adb push STAGE/bin/batteryctl /data/local/tmp/batteryctl
adb shell su -c 'chmod 0755 /data/local/tmp/batteryctl'
adb shell su -c '/data/local/tmp/batteryctl'            # one sample: last line "batteryctl: ok"
adb shell su -c '/data/local/tmp/batteryctl watch 60'   # plug and unplug in that minute: a line for each change
# the raw facts, for docs/hardware.md
adb shell su -c 'cd /sys/class/power_supply; ls; for d in *; do echo "$d: type=$(cat $d/type 2>/dev/null) online=$(cat $d/online 2>/dev/null)"; done; for n in capacity status present temp voltage_now current_now current_avg charge_full charge_full_design cycle_count battery_cycle; do echo "$n=$(cat battery/$n 2>/dev/null)"; done'
adb shell su -c 'rm /data/local/tmp/batteryctl'
```

What to see: `sample:` with One UI's percent, `plugged=0` on battery and `plugged=1 charging=1` on a charger, voltage
about 3500..4500 mV, temperature about 200..450, current in hundreds of mA with the sign following the charger.

The whole path works when an iOS session's lock screen shows the same percent and the bolt on a charger. In
xnuhost's log: `battery: on: ...`; in the guest's: `ONEIOS BATTERY: on: IOPMPowerSource published at N%`.
