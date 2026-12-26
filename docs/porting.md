# Port OneiOS to a new Android phone

Start with a **hosted session**: iOS runs alongside Android, and you can test boot, graphics and input before changing who owns the phone's display and input. Adding a host-table row is not proof that the phone boots. Takeover and standalone Treble are separate milestones.

## 1. Record the exact device and collect a baseline

Check the [supported devices](../README.md), [forks](forks.md), and [tracker](https://hackios.appaiproxy.com) before duplicating a port. Record the retail model **and** Android codename, SoC/GPU, Android build, kernel version, amount of RAM and panel modes. Snapdragon and Exynos versions of the same retail phone are different targets. Use an authorized test phone with a known recovery path and backups. The commands below assume Android is running normally, no iOS session is open, and ADB is authorized. The hardware snapshot requires working root on the test phone; it does not obtain it.

From the repository root, build the CLI from the same checkout you plan to test:

```sh
cargo build --release --locked --manifest-path tools/oneios-tool/Cargo.toml
T=tools/oneios-tool/target/release/oneios-tool
adb devices -l
mkdir -p out/port-baseline
"$T" phone status > out/port-baseline/status.txt
"$T" phone hw --out out/port-baseline/hw
"$T" phone cpu > out/port-baseline/cpu.txt
```

If more than one device is connected, set `ANDROID_SERIAL` to the chosen ADB serial or pass `phone -s SERIAL`. Do not include the serial in public reports.

| Evidence | How to use it |
| --- | --- |
| `phone status` | Record the detected host row, the property that selected it, root and session state. An unknown row is expected for a new model. A nearby model selected by SoC alone is not proof of compatibility. The CLI prediction does not replace the runtime's effective settings at boot. |
| `hw.txt`, `props.txt`, `version.txt`, `cpuregs.txt`, `kernel.config` (when available), `phone cpu` | Establish board, kernel, CPU topology, frequency domains and memory baseline; do not copy another SoC's affinity or performance policy. |
| `drm.txt`, `treble.txt` | Start with panel modes, named GPU and memory-sharing nodes, and vendor HAL manifests. `drm.txt` checks the named `card0-DSI-1` connector only; blank output is not proof the panel is unsupported. Node presence is not proof of working scanout or buffer sharing. |
| Input, audio, brightness, battery, thermal and sensors | Confirm the actual input device and axes, brightness range, audio route, sensor names and units. Start with [Treble backend diagnostics](treble.md#inspecting-a-new-treble-phone-read-only) and the [bridge READMEs](../runtime/bridges/README.md). For the staged Qualcomm sensor tool, `"$T" phone qrtr` is an optional lookup, not proof that sensor streams work. |

`phone hw` collects named paths only and refuses to run during a guest session. If it misses a device-specific property, read the **specific** property or known path; do not recursively scan `/sys` or `/proc`. The historical [S25 probe script](../tools/probe/s25-probe.sh) is supplemental for that family, not a generic prerequisite; it can run a GPU check when staged tools are present. The [shell preflight](../scripts/port/verify-host.sh) checks known host tuples. It is not discovery, and it can reject a new phone before its profile is added. Keep the raw snapshot and logs local. Review and redact identifiers, addresses, account data and personal log content; share just the excerpts needed to reproduce the finding.

## 2. Add the smallest device profile

| Change | Where |
| --- | --- |
| Host match and tested defaults | [Runtime host table](../runtime/bridges/hw/host_device.rs) and its [CLI mirror](../tools/oneios-tool/crates/oneios-phone/src/host.rs). Use the same stable device slug and settings in both. Add a positive case for the measured model and negative cases for siblings, the other SoC variant, and an unrelated phone on the same platform. |
| Device facts and testing status | `profiles/host-<device>-<soc>.toml` is a **record**, not the runtime's source of defaults. Add a `docs/<device>.md` record with measured facts, inferences and unknowns marked separately. [S25's record](s25.md) shows the format. |
| App and package discoverability | [Manifest generator](../tools/oneios-tool/crates/oneios-phone/src/devices.rs) and the generated [devices.json](../devices.json). Check the offered iOS build IDs and tested/experimental state. Do not copy another model's build list or claim that a guest version works from a host test. If the app needs changes beyond the manifest, handle that in OneOS and link the companion PR. |
| Preflight and fixtures | Update the [shell gate](../scripts/port/verify-host.sh) and its [stand-in tests](../scripts/port/test-verify-host.sh) if adding the tuple to its supported cases. The runtime/CLI match and shell preflight are separate checks. |

Read the [matcher](../runtime/bridges/hw/host_device.rs) before adding selectors. Model detection uses prefixes; the fallback path can match on codename, SoC, platform or the device-tree compatible string. Filling out all the columns does **not** make them an AND condition. If a broad match can apply the wrong defaults, tighten the match in both implementations and pin it with regression tests instead of depending on row order. Explicit session settings can override profile defaults; use a normal config snapshot when debugging unexpected selections.

Keep the initial row hosted-only (`takeover: false`). Start with existing options and measured values, not performance settings borrowed from a different phone. A panel fallback is a physical mode (`WIDTHxHEIGHT@HZ`), not an FPS result. `corner-radius` takes guest **points**, not physical pixels: for a same-size 3× guest, a measured 101 px corresponds to about 34 points. Keep the original pixel value in the hardware record. Do not change defaults for another device to make yours boot.

Regenerate the manifest rather than hand-editing it:

```sh
cargo run --release --locked --manifest-path tools/oneios-tool/Cargo.toml -- devices --json > devices.json
```

## 3. Bring up one layer at a time

1. **Hosted baseline.** Use an image for the exact guest build you are testing and its matching runtime/kernel; follow [Building OneiOS](building.md). Use a supported software/2D path first (`gpu=2d` where that guest build supports it). Prove guest boot, first frame, visible Home Screen, touch and a clean return before adding higher refresh, exclusive input or acceleration. Do not infer that a black screen is a GPU bug until the boot markers show how far the guest got.
2. **Existing backends before new drivers.** Review the [hardware](hardware.md) and [Treble](treble.md) docs. Use an existing Samsung or Treble backend for each subsystem when it works; if hardware differs, change the relevant bridge under `runtime/bridges/` and add a stand-in fixture. Validate both failure and fallback. Check input coordinates in portrait and landscape independently of panel dimensions. Identify the case/battery/SoC sensors and keep their measurements separate; preserve thermal and recovery safeguards.
3. **Acceleration and display.** Follow the [GPU pipeline guide](gpu.md). Separate guest rendering, host GPU submission and sync, and the final display present. `gpu=auto` can fall back to 2D; `/dev/kgsl-3d0` or a render node does not prove 3D. Record the actual backend, buffer path and successful present/frame counters, not just a 120 Hz panel mode. Compare a fixed workload at the same resolution, refresh, brightness and starting temperature. Keep device-specific changes scoped and separately reviewable.
4. **Takeover is a separate change.** Only consider it after hosted is stable. Test display ownership, input and the recovery chord, USB/ADB through switch and return, brightness/thermal restoration, and home/lock/wake behavior on real hardware. Do not advertise takeover, always-on display, or double-tap wake from a capability probe alone.

## 4. Test and submit evidence

These focused host tests cover the profile, the mirrored tables and the generated manifest. Run the relevant bridge tests for any new behavior, and [the wider suite](building.md) before claiming broad compatibility.

```sh
cargo test --locked --manifest-path tools/oneios-tool/Cargo.toml -p oneios-phone
cargo test --locked --manifest-path runtime/Cargo.toml -p onebridges --lib hw::
cargo test --locked --manifest-path runtime/Cargo.toml -p xnuhost --lib config::
sh scripts/port/test-verify-host.sh
git diff --check
```

For a first boot on the prepared test phone, keep `session-mode=hosted` and record the existing config locally before editing it. Use [the documented staging flow](building.md), then check the staged image with `"$T" phone image-check`. Start the guest with the app or `"$T" phone switch` on a compatible staged setup; watch from a second terminal:

```sh
"$T" phone log --follow --markers --save out/port-baseline/session.log
# After reproducing the issue or finishing the test, from another terminal:
"$T" phone return
"$T" phone log --list
"$T" phone log --file outcome
```

The outcome log may not exist until the run ends. Record the first failing stage (switch, guest kernel, launchd, backboardd, SpringBoard, display or return). A first-frame marker is not a usable Home Screen; visually check the panel and input. If reporting a return, wait for Android to come back and confirm it was restored in place rather than rebooted. Use `phone log --display --gpu` for frame/backend evidence, `phone log --hid` for touch and keys, and `phone pull-log OUT_DIR` if the guest's own log is needed. Report which commands ran, which hardware features worked, what failed, and what you did not test.

Open a focused PR to `main` with the model/codename/SoC, exact Android firmware and iOS build, changed files, host results, and short redacted phone excerpts. If you only have stand-in results, label the profile **experimental / host-tested only**. Update the tracker after a phone result, not on the basis of a profile-only PR; see the [tracker workflow](../skills/iosonand/SKILL.md).
