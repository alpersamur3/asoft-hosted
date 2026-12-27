# Project Treble / GSI Hardware Backend

How OneiOS discovers and talks to hardware on generic Project Treble / GSI Android devices (Qualcomm Snapdragon,
Samsung Exynos, MediaTek Dimensity/Helio, Google Tensor, and AOSP/TrebleDroid GSIs) without modifying any Galaxy S24
Ultra default.

- Hardware backend audit and per-bridge status: [hardware.md](hardware.md) section 7e
- Host device table (Samsung models + first non-Samsung Treble device `xiaomi-mi-a3`): [hardware.md](hardware.md) section 7h
- First non-Samsung Treble test device (Xiaomi Mi A3 / `laurel_sprout`, SM6125): [laurel-sprout.md](laurel-sprout.md)
- Multi-device forks and porting notes: [forks.md](forks.md)
- Overall system architecture: [architecture.md](architecture.md)

## 1. Project Treble and GSI Vendor Contracts

Android Project Treble separates the system/framework partition (`/system`) from the hardware-specific vendor and ODM
partitions (`/vendor`, `/odm`) behind versioned, stable IPC interfaces described by **VINTF** (Vendor Interface)
manifests:

1. **VINTF manifests and fragments**:
   - `/vendor/etc/vintf/manifest.xml` and `/vendor/etc/vintf/manifest/*.xml`
   - `/odm/etc/vintf/manifest.xml` and `/odm/etc/vintf/manifest/*.xml`
   - Each `<hal format="aidl|hidl">` entry declares the package `<name>`, interface `<version>`, and registered
     instances (`<fqname>` or `<interface><name>...</name><instance>...</instance></interface>`).
2. **AIDL vs HIDL binder transport**:
   - **Stable AIDL** (Android 11+ mandatory for new HALs; standard on Android 13–17): registered on `/dev/binder` with
     `servicemanager` (`android.os.IServiceManager`, handle `0`), tagged with VINTF stability (`0x3f`). OneiOS calls
     AIDL HALs directly from Rust (`runtime/bridges/hal/binder.rs`, `aidl.rs`) with no Android shared libraries except
     in dynamic helpers (`oneios-camera`, `oneios-audio`, `oneios-encoder`).
   - **HIDL** (Android 8–12 legacy vendor partitions, still seen on MediaTek/older Qualcomm/GSI targets): registered on
     `/dev/hwbinder` with `hwservicemanager`. OneiOS's Bluetooth bridge (`runtime/bridges/bt/hci_hidl.rs`) already
     speaks both HIDL 1.1/1.0 and AIDL `IBluetoothHci/default`.
3. **Kernel/sysfs/DRM/NDK contracts**:
   - **Audio & Video codecs**: Android NDK `libaaudio.so` (AAudio) and `libmediandk.so` (MediaCodec / Codec2
     `android.hardware.media.c2`) are already Treble-neutral across SoCs.
   - **Input**: Linux `evdev` (`/dev/input/event0..31` / `event0..63`) probed strictly by ioctl capability bits
     (`INPUT_PROP_DIRECT`, `ABS_MT_*`, `KEY_POWER`/`KEY_VOLUME*`) without grabbing side keys.
   - **Backlight**: `/sys/class/backlight/{panel0-backlight,panel1-backlight,backlight,lcd-backlight,panel}` plus
     SoC-named panel backlight nodes (`mt6370_pmu_bled`, `sprd_backlight`, `qcom-wled`, `amdgpu_bl0`) and AOSP's
     standard Lights HAL LED node `/sys/class/leds/lcd-backlight` (named paths only — never a broad sysfs walk).
   - **Thermal & Power**: AIDL `android.hardware.thermal.IThermal/default` and `android.hardware.health.IHealth/default`
     first; vendor-neutral `/sys/class/thermal/thermal_zone*` classification and `/sys/class/power_supply/*` discovery
     when AIDL is absent or incomplete (`hw-backend-fallback=1`).
   - **GPU & Display**: `/dev/kgsl-3d0` (Qualcomm Adreno KGSL), `/dev/dri/renderD128..135` (`amdgpu`/`sgpu`, `msm`,
     `panfrost`/`panthor`, `mali`, `powervr`), `/dev/mali0` (proprietary ARM Mali), `/dev/pvrsrvkm` / `/dev/pvr_sync`
     (Imagination PowerVR), `/dev/udmabuf`, `/dev/dma_heap/*`, DRM KMS `/dev/dri/card0..7`, and `oneios-display`
     SurfaceControl / `AHardwareBuffer` composition.

## 2. Reference Architecture Survey (TrebleDroid, Open Mapple, OneOS, Droid-VM, Forks)

| Reference | Architecture | Key Lessons Applied in OneiOS's Treble Backend |
|---|---|---|
| **TrebleDroid / phhusson GSI** | Single system image booting over unmodified vendor partitions across Qualcomm, Exynos, MediaTek, Unisoc, and Tensor devices. | Read VINTF manifests instead of assuming vendor service names; probe `/sys/class/leds/lcd-backlight` alongside `/sys/class/backlight/*`; negotiate `ICameraProvider` instances (`internal/0`, `legacy/0`, `default`, `external/0`); fall back gracefully when a vendor omits optional HAL fields (e.g. `IThermal` without `SKIN`). |
| **Open Mapple** (`github.com/open-mapple`) | Bare-metal XNU-on-Android custom-ROM ecosystem (Realme 8i `spaced`/MT6781, Redmi Note 10 Pro `sweet`/SM7150, Pixel 4a `sunfish`) organized with Android-style repo manifests (`manifest`, `mapple_vendor`, `mapple_build`), layered SoC/device trees (`xnu_kernel_mediatek_common`, `xnu_kernel_mediatek_mt6781`, `xnu_kernel_qcom_common`, `xnu_device_*`), vendor-split GPU stacks (`mapple_gpu_mali` on Mesa/Panfrost vs `mapple_gpu_adreno`), and `mapple_splitboot` dual-boot. | Unlike Open Mapple's bare-metal kernel/bootloader ports, OneiOS runs hosted XNU as a Linux process over Android's stock kernel and Treble vendor partition (zero flashing, instant switch back to Android). Open Mapple's clean separation inspires our **3-tier layering**: (1) generic Project Treble contract (`hw/treble.rs`), (2) SoC/GPU family classifiers (Adreno KGSL vs Xclipse amdgpu vs mainline `msm` vs Mali Panfrost/Panthor vs proprietary `/dev/mali0` vs PowerVR; MediaTek `mtkts_*`/`mtk-gauge`/`mt6370_pmu_bled` alongside Qualcomm, Tensor, and Exynos), and (3) minimal device-specific quirk rows in `host_device.rs`. |
| **OneOS / Droid-VM / UniXNU** | OneOS stops Android's framework (`zygote`/`system_server`) while keeping vendor HALs, SurfaceFlinger, and the Linux kernel alive; Droid-VM/UniXNU provide hosted XNU, virtio transports, and `drm2kgsl`. | Preserves the OneOS safety contract on every Treble device: never grab side keys, never run realtime threads, never write `/sys/power`, never leave the session cgroup/namespace, and restore host state cleanly on return. |
| **OneiOS multi-device forks** ([forks.md](forks.md)) | Galaxy S25 Ultra/S25/S25+ (SM8750), S26 Ultra/S26/S26 Exynos (SM8850 / s5e9965), Galaxy A56 (Exynos 1580 / Xclipse 540 amdgpu). | Showed concrete failure modes when Samsung-specific assumptions meet other devices: `cpu-hw-trip-*` pseudo-zones on SM8850, `IThermal` omitting `SKIN`, non-`card0` KMS layouts, non-Adreno GPUs needing clean 2D or amdgpu routing, and non-evdev vibrators needing AIDL `IVibrator`. |

## 3. Codebase Gap Audit (Samsung/S24 Ultra vs Project Treble)

| Subsystem | Samsung / S24 Ultra Default (`samsung`, unchanged) | Gap Found on Non-Samsung Treble Devices | Project Treble Backend Implementation (`treble` / `auto`) |
|---|---|---|---|
| **Backend selection & probing** | `hw-backend=samsung` (default), `hw-backend-fallback=0`, Samsung `galaxy-*` rows in `host_device.rs`. | No VINTF manifest reader, no unified hardware capability prober, no CPU ISA/PAC check, no `auto` selector for non-Samsung Android hosts. | Added `runtime/bridges/hw/treble.rs` (zero-dependency VINTF XML parser, read-only `/proc/cpuinfo` ARMv8.3 PAC/LSE/RCpc probe `probe_cpu_isa`, and named-path sysfs/DRM/GPU/Wi-Fi prober), `treble_power.rs` (read-only cpufreq/devfreq/cooling/ADPF), `treble_input.rs` (bitmask evdev classifier with `never_grab` side keys), `treble_hal.rs` (full HAL readiness matrix + host HAL verdict for iOS), `hw-backend=auto` (resolving non-`galaxy-*` / `hw-backend=treble` table rows like `xiaomi-mi-a3` and unlisted non-Samsung phones to `treble`), `bridgectl treble`, and `oneios-tool phone hw` `treble.txt`. |
| **Thermal & Power management** | `Sensors::find` matches only Qualcomm/Samsung zones (`cpu-*`, `cpuss-*`, `gpuss-*`, `ddr`, `xo-therm`), Samsung `/sys/class/sec/sec-ap-thermistor`, and `/sys/class/power_supply/battery/lrp`. | `IThermal` AIDL works when registered, but non-Samsung `IThermal` HALs that omit `SKIN`/`BATTERY` fell back only to Samsung `lrp`/`sec-ap-thermistor`; HIDL-only Treble devices with `hw-backend-fallback=1` missed Tensor (`BIG`/`MID`/`LITTLE`/`G3D`/`virtual-skin`), MediaTek (`mtkts_*`, `soc_max`), Exynos (`MIF`, `sgpu`, `xclipse`), and generic (`shell_front`, `quiet-therm`) zones. | Added `classify_thermal_zone` (excluding `cpu-hw-trip-*`, `*-trip*`, `bcl*`, `*_lvl*`) and `thermal::TrebleZones` with kernel `trip_point_*` medians. In Treble mode, `IThermal/default` remains primary, supplements missing `SKIN`/`BATTERY` from generic Treble zones if Samsung `lrp`/`ap` are absent, and falls back to `TrebleZones` on non-Samsung hosts when `hw-backend-fallback=1`. VINTF probe also reports `android.hardware.power` (`IPower` / ADPF) availability alongside existing `uclamp` / `cpufreq` support (`runtime/bridges/cpu/`, `thermal/clocks.rs`). |
| **Battery / Power supply** | Hardcoded `/sys/class/power_supply/battery` and charger list `usb,ac,wireless,pogo`. | Non-Samsung devices name fuel gauges `mtk-gauge`, `bms`, `maxfg`, `max1720x_battery`, or `Battery`, and chargers `Mains`, `tcpm-source-psy-*`, `usb-pd`, `wls`. | `IHealth/default` AIDL remains primary in Treble mode; added `discover_power_supplies` (`type == "Battery"` and charger `type` detection excluding `otg`, `reverse`, `boost`, `dc`) and `battery::read_raw_treble` as generic sysfs fallback when `hw-backend-fallback=1`. |
| **Backlight & Touch IC** | `/sys/class/backlight/panel` -> `panel0-backlight` -> dir scan; halved 510/51000 ranges; Samsung `/sys/class/sec/tsp*/enabled`. | `TREBLE_NAMES` only checked 5 `/sys/class/backlight/*` names, missing AOSP Lights HAL `/sys/class/leds/lcd-backlight` and SoC-named backlights (`mt6370_pmu_bled`, `sprd_backlight`, `qcom-wled`, `amdgpu_bl0`). | Extended Treble named-path lookup (`panel_find_named`) with `TREBLE_BACKLIGHT_EXTRA` and sibling `../leds/lcd-backlight` (still strictly named paths, zero directory listing, touch IC untouched). |
| **Camera** | `backend_hal/ffi.rs` hardcoded `android.hardware.camera.provider.ICameraProvider/internal/0`; `xnuhost` did not log `hw::select(Bridge::Camera)`. | Non-Samsung/MediaTek/GSI devices register `ICameraProvider/legacy/0`, `default`, `external/0`, or vendor-named instances; older devices use HIDL `2.4`–`2.7`. | Added VINTF-backed `discover_provider_instances` in `onecamera::backend_hal` (with `ONEIOS_CAMERA_PROVIDER` override, keeping `internal/0` first for S24 Ultra), wired retry loop + refcount cleanup in `ffi.rs`, and added `hw::select(Bridge::Camera)` in `session/bridges.rs`. VINTF diagnostics report HIDL-only camera providers cleanly. |
| **GPU acceleration** | Checks `/dev/kgsl-3d0` (Adreno) and `/dev/dri/renderD128` (`amdgpu`/`sgpu` for Xclipse); falls back to 2D. | No structured classification for mainline `msm`, ARM Mali (`panfrost`/`panthor` vs `/dev/mali0`), Imagination PowerVR (`/dev/pvrsrvkm`), `/dev/udmabuf` limits, `/dev/dma_heap/*`, Vulkan ICDs, or VINTF composer/allocator HALs. | Added named-path `probe_gpu` classifying `KgslAdreno`, `DrmAmdgpu`, `DrmMsm`, `DrmMali`, `MaliProp`, `PowerVr`, `GenericDrm`, and `Software2d`; logged concisely in `xnuhost` (`gpu: treble probe: ...`) on 2D non-KGSL or `hw-backend=treble` boots (zero extra work on S24 Ultra). |
| **Display (DRM & SHM)** | `display=drm` hardcoded `/dev/dri/card0`; `display=shm` already uses SurfaceControl + AHB (`oneios-display`). | Multi-card SoCs (separate GPU and display DRM devices) may expose the built-in panel on `/dev/dri/card1`..`card7`. | Added `discover_drm_card` and `kms::open_for_backend`: Samsung default stays `/dev/dri/card0`; `hw-backend-display=treble` probes `/dev/dri/card0..7` for a connected built-in panel (`DSI`, `eDP`, `LVDS`, `DPI`) before falling back to `card0`. Samsung `panel_vrr` already no-ops cleanly on non-Samsung panels. Verified live on Xiaomi Mi A3 (`laurel_sprout`) in standalone Treble mode (`scripts/phone/treble-standalone.sh`: Android framework + `vendor.hwcomposer-2-4` stopped, triple-buffered KMS `720x1560@60` on `/dev/dri/card0`). |
| **Wi-Fi** | Hardcoded `"wlan0"` in `session/bridges.rs`; AIDL `ISupplicant/default` + nl80211 already vendor-neutral. | Some Treble devices expose the primary STA interface as `swlan0`, `mlan0`, or `wifi0`. | Added named-path `discover_wifi_iface` (`wlan0`, `swlan0`, `mlan0`, `wifi0`, `wlp1s0`, checking `phy80211`/`wireless`, never P2P/AP) and wired `hw::select(Bridge::Wifi)` in `session/bridges.rs` (Samsung default stays `"wlan0"`). |
| **Bluetooth** | `hci_hidl.rs` probes HIDL 1.1 -> HIDL 1.0 on `/dev/hwbinder`, then AIDL `IBluetoothHci/default` on `/dev/binder`. | Already supports both HIDL and AIDL; missing Samsung `/mnt/vendor/efs/bluetooth/bt_addr` already falls back to a deterministic generated MAC. | Tracked in `VintfManifest::subsystem_summary` (`bridgectl treble`). |
| **Audio, Codec, Input** | AAudio (`oneios-audio`), MediaCodec (`oneios-encoder`), evdev capability scan (`input.rs`, `pen.rs`). | Already vendor-neutral; side keys are never grabbed. | Tracked in `VintfManifest::subsystem_summary` (`audio`, `codec2`). |
| **Ambient light / Motion sensors** | Qualcomm SSC over QRTR (`sensors=auto`) or Samsung evdev `als_rear`. | Generic Treble devices without Qualcomm SSC expose sensors via AIDL `android.hardware.sensors.ISensors/default` (FMQ transport, not yet implemented). | Cleanly reported in VINTF summary (`sensors`); `brightness` logs `treble: missing` cleanly without failing boot, and `sensors=auto` gracefully disables SSC when QRTR service 400 is absent. |

## 4. Treble Power, Input, and HAL Readiness Modules

Beyond the core VINTF/thermal/GPU prober in `runtime/bridges/hw/treble.rs`, three read-only subsystem discovery
modules provide full Project Treble classification and host HAL readiness checks for booting iOS (all taking a
`root: &Path` for host testing and using zero `unsafe`):

1. **Power management, cooling & DVFS (`runtime/bridges/hw/treble_power.rs`)**:
   - Strictly read-only — **never opens or writes `/sys/power`** or any sysfs node.
   - Probes `/sys/devices/system/cpu/cpufreq/policy0..15` (`related_cpus`, `cpuinfo_min_freq`, `cpuinfo_max_freq`,
     `scaling_governor`, `scaling_available_governors`) and classifies heterogeneous clusters into `uniform`, `little`,
     `mid`, `big`, and `prime` tiers across Qualcomm, Tensor, Exynos, and MediaTek SoCs.
   - Probes GPU `devfreq` nodes (`/sys/class/kgsl/kgsl-3d0/devfreq` and GPU-named `/sys/class/devfreq/*` entries:
     `min_freq`, `max_freq`, `cur_freq`, `governor`) and thermal cooling devices
     (`/sys/class/thermal/cooling_device0..31`: `type`, `cur_state`, `max_state`).
   - Detects VINTF `android.hardware.power.IPower`, `android.hardware.power.stats.IPowerStats`,
     `android.hardware.thermal.IThermal` (AIDL & HIDL 1.x/2.0), and ADPF hint-session support (AIDL `IPower` >= v2).
2. **Generic input / evdev capability classifier (`runtime/bridges/hw/treble_input.rs`)**:
   - Reads `/sys/class/input/event0..63/device/{name,properties,capabilities/{ev,abs,key}}` without opening or grabbing
     `/dev/input/event*`.
   - Parses Linux multi-word space-separated hex bitmasks cleanly across both 64-bit and 32-bit kernel word widths
     (`SysfsBitmask`), classifying `Touchscreen`, `Stylus`, `SideKeys`, `Keyboard`, `Gamepad`, and `Other` purely from
     capability bitmasks (no hardcoded Samsung device names).
   - **Way-back safety invariant**: any device advertising `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`, or `KEY_POWER` gets
     `never_grab = true`, so no Treble runner or bridge ever `EVIOCGRAB`s the hardware return keys. It is classified
     `SideKeys`, except a direct touch screen (`INPUT_PROP_DIRECT`, `BTN_TOUCH`, `ABS_MT_POSITION_X/Y` or `ABS_X/Y`)
     that also reports `KEY_POWER` for double-tap-to-wake (the Mi A3's FocalTech `fts_ts`, event2): that one stays
     `Touchscreen` (read, never grabbed). Phone-booted on the Mi A3 2026-11-30: touch frames reach iOS 103-408 us after
     the scan ([laurel-sprout.md](laurel-sprout.md) 7).
3. **Full HAL readiness matrix & host HAL verdict (`runtime/bridges/hw/treble_hal.rs`)**:
   - Evaluates five structured subsystem rows over `VintfInventory` + `/dev` + `/vendor` + `/system`:
     **graphics/display** (`IComposer`/`composer3`, `IAllocator`, `IMapper`, Vulkan ICDs, GPU render node, `SurfaceFlinger`
     vs `DRM/KMS` recommendation), **camera** (AIDL `ICameraProvider` instances + HIDL `2.4`–`2.7` fallback),
     **audio/media** (`audio`/`audio.core`, `libaaudio.so`, Codec2 `IComponentStore`, `libmediandk.so`),
     **connectivity** (`IWifi`/`ISupplicant`/`IHostapd`, `IBluetoothHci` AIDL/HIDL, `IRadio`), and
     **sensors/haptics** (`ISensors`, `IVibrator`, evdev `EV_FF`).
   - Produces an explicit `TrebleVerdict` (`Ready`, `Degraded(reasons)`, or `Missing(reasons)`) evaluating whether the
     host Android device's Project Treble vendor HALs can back an iOS session on OneiOS, checking `/dev/binder`,
     `/dev/hwbinder` (when HIDL HALs are declared), `/vendor/etc/vintf/`, display/GPU, and touchscreen/side-key input
     readiness.

## 5. Usage and Porting Workflow

### S24 Ultra Default Guarantee

When `hw-backend` is omitted (the built-in default), `HwSettings` stays `Backend::Unset`, every bridge selects
`Backend::Samsung` (`the default`), `hw-backend-fallback` stays `0`, and **zero Galaxy S24 Ultra defaults or log lines
change**.

### Enabling the Project Treble Backend

In `/data/local/tmp/oneios/config/xnuhost.conf` (or via `--set` / `--hw-backend`):

```ini
# Automatic: keeps Samsung/known host-table phones on samsung, switches non-Samsung Android phones to treble
hw-backend=auto
hw-backend-fallback=1

# Or force Treble explicitly for every bridge (strict: fallback=0; forgiving: fallback=1)
# hw-backend=treble
# hw-backend-fallback=1

# Optional per-bridge override (wins over hw-backend)
# hw-backend-backlight=samsung
```

Optional environment variable for non-standard AIDL camera provider instances:

```sh
ONEIOS_CAMERA_PROVIDER=legacy/0   # or full android.hardware.camera.provider.ICameraProvider/legacy/0
```

### Inspecting a New Treble Phone (Read-Only)

Run `bridgectl treble` on the phone as root (or offline on a PC against a captured root/props snapshot):

```sh
# On the phone (read only, safe while Android is running):
bridgectl treble

# Offline replay on a PC:
ONEIOS_HOST_PROPS=phone.props ONEIOS_HOST_ROOT=/path/to/snapshot bridgectl treble
```

`oneios-tool phone hw --out DIR` also captures `treble.txt` (VINTF manifests and named GPU/DRM/backlight node presence
without walking sysfs).

## 6. Verification Status and Phone Proof Lines

- **Status (2026-12-01)**: **Phone-booted on Xiaomi Mi A3 (`laurel_sprout`, SM6125, Linux 4.14.357)** in
  zero-LineageOS standalone Project Treble GSI mode (`scripts/treble/build-gsi.sh` on slot `_b`, live root USB `adb`
  via `configfs=1`, KMS `720x1560@60`, KGSL SVM 3D Metal on Adreno 610v1, iOS 27.2.1 `24B156` to Apple logo /
  `SpringBoard` -> `PosterBoard`; see [laurel-sprout.md](laurel-sprout.md) section 7).
- **Open on the Mi A3 (2026-12-01):** the `24B156` boot draws its first frame at +223 s but stays slow and unresponsive
  for hours (`thermal: host CPU 324% (sys 292%)`, `lsd` about 100%). Most likely (inferred from the host `sys` time, not counted) a `SIGILL` storm into the task stub's
  in-stub emulation. The fix lowers shared-cache dylib page 0 past its load commands, in xnuhost and in the `A64T` table,
  and adds `stub-fast` / `dsc-header pages lowered` counters to the `non-pac-emu:` line. It is host-tested only, not
  booted: see [laurel-sprout.md](laurel-sprout.md) section 7, last part.
- **Mi A3 resets at the home screen (2026-12-01, phone-booted):** with that fix the boot reached SpringBoard in about
  89 s (was about 188 s), but Linux reset twice about 4 minutes in, while the home screen's GPU buffers grew:
  `reboot,tz-xpu-uio`, after `kgsl ... GPU PAGE FAULT ... name=xnuhost` (UCHE: SP) in the pstore console; then
  `kernel_panic,oom`: `xnu-cpu4 invoked oom-killer ... oom_score_adj=-1000`, `Out of memory and no killable
  processes`. Causes and fixes:
  - The KGSL SVM 3D renderer's buffers are host memory outside the guest (a 256 MiB SVM slice per client), but the
    Mi A3 row had `ram-gpu-reserve=0` (set when the phone ran 2D only), so `ram=auto` locked 3840 MiB. The row now
    has `ram-gpu-reserve=1024M` (guest about 2.75 GiB); `ram-gpu-reserve=1024M` was also added to the phone's
    `xnuhost.conf` for the running image.
  - xnuhost, started by `init`'s `oneios_treble` service, inherited `oom_score_adj=-1000`, so the kernel panicked
    instead of ending xnuhost. On `hw-backend=treble` xnuhost now raises it to 0 at the start
    (`session/memory.rs` `treble_oom_adj`; it only raises, never lowers). Proof line: `memory: oom_score_adj -1000
    inherited from init raised to 0 (hw-backend=treble)`.
  - The GPU page fault itself is being looked at separately (`gpu3d_kgsl_svm.rs`).
  - A hard reset loses the unsynced `xnuhost.log`. Stream it to the build machine while testing (`adb shell 'tail -n
    +1 -F /data/local/tmp/oneios/logs/xnuhost.log' > FILE`), and read the last console from
    `/sys/fs/pstore/console-ramoops-0` and the reason from `getprop sys.boot.reason`.
- **Still open on the Mi A3 (2026-12-01, phone-booted, not fixed): `reboot,tz-xpu-uio` 218-352 s after power-on.**
  With the GPU fixes up to 73cd1882 (guards, BO lifetime, fingerprints) there is no GPU page fault any more, but every
  session with xnuhost resets about 4 minutes in, with nothing in the pstore console or `xnuhost.log` before it (last
  lines are routine `perf:` / `sensors:` / `oneios-gpu-*`). Phone A/B boots, each one session:
  - The GSI alone (init's payload check made to fail, so no xnuhost and no CPU/GPU tuning): up 8 min, no reset.
  - `bluetooth=sim`: reset at about 236 s. Bluetooth is not it.
  - KGSL left on `msm-adreno-tz` and CPUs on `schedutil` (the init's `performance` / `pwrlevel` / `core_ctl` block
    removed by hand on the phone, not in git): reset 250 s after xnuhost started. The clock locks are not it.
  - Ruled out by the logs: KGSL snapshot / crash dumper (it always prints first), SMMU faults (they print),
    `gunyah.rs` and `treble_power.rs` probes (not run by xnuhost).
  - Not yet run: a `gpu=2d` session (disables 3D for one boot; needs the owner's OK) to tell whether the KGSL SVM
    path is needed for the reset. The SVM fingerprint scan (about 18 GB per 10 s, nearly all unchanged) needs a guest
    change to cut: darwin Turnip lists only IB1 BOs in `GEM_SUBMIT`, and this 4.14 kernel has no soft-dirty tracking.
  - Separate fault: the GSI's `lmkd` aborts at every start (`libmemevents.so` static constructor) and `init` restarts
    it every 5 s.
- First non-Samsung Treble test device: **Xiaomi Mi A3 (`laurel_sprout`, SM6125)** ([laurel-sprout.md](laurel-sprout.md),
  `profiles/host-xiaomi-mi-a3-sm6125.toml`, `xiaomi-mi-a3` row in `host_device.rs`).
- Host tests covering this backend:
  - `runtime/bridges/hw/test_treble.rs`: VINTF XML parsing (Qualcomm, Pixel Tensor, MediaTek HIDL/AIDL fragments,
    malformed XML), multi-SoC thermal zone classification, generic `power_supply` discovery (with OTG/dc exclusion),
    backlight + AOSP LED discovery, multi-vendor GPU/DRM/Wi-Fi probing (including 4.14 KGSL without `/dev/udmabuf`),
    read-only `/proc/cpuinfo` ARMv8.0 vs ARMv8.3+ PAC/LSE/RCpc probing, `hw-backend=auto` resolution, synthetic
    **Xiaomi Mi A3 (`laurel_sprout`)** end-to-end integration test, and S24 Ultra default invariance.
  - `runtime/bridges/hw/test_treble_subsystems.rs`: multi-cluster Qualcomm/Tensor/MediaTek cpufreq & GPU devfreq
    parsing, cooling devices, ADPF detection, 32-bit and 64-bit sysfs hex bitmask parsing and `never_grab` side-key
    protection, HAL readiness matrix across AIDL-only (Android 14–16), HIDL-only (legacy Treble/GSI), DRM-only, and
    missing-vendor scenarios, and S24 Ultra default invariance.
  - `runtime/bridges/thermal/tests.rs` (`treble_multi_soc_zones`), `runtime/bridges/battery/tests.rs`
    (`treble_power_supply_discovery`), `runtime/bridges/brightness/tests.rs` (`treble` + LED backlight),
    `runtime/bridges/camera/backend_hal.rs` (`treble_camera_provider_discovery`),
    `runtime/xnuhost/src/config/tests.rs` (`hw_backend_auto_and_s24_ultra_default_invariance`), and
    `tools/oneios-tool/crates/oneios-phone/src/hw.rs` (`the_script_reads_named_files_only`).
- **Expected proof lines on a real non-Samsung Treble phone boot (`hw-backend=auto` or `hw-backend=treble`)**:
  - `bridgectl treble`: prints `treble: recommended hw-backend=treble (gpu=...)`, `cpu isa: ...` (ARMv8.3+ PAC vs ARMv8.0
    no-PAC guidance), VINTF HAL table, classified thermal
    zones, battery/charger supplies, backlight path, camera AIDL/HIDL providers, GPU summary, DRM card, Wi-Fi iface,
    `power/dvfs:` (cpufreq cluster tiers, GPU devfreq, cooling devices, ADPF), `input:` (classified evdev devices with
    `[never_grab]` on side keys), `hal readiness:` (5-row matrix), and `treble host-hal: ready|degraded|missing`,
    ending with `ok`.
  - `xnuhost.log`:
    - `hw: thermal: backend treble (...)` followed by `thermal: on: the thermal HAL ...` (with `(SKIN)` or `(skin zone)`)
      or `thermal: on: N treble zones; ...` when `hw-backend-fallback=1` on a HIDL-only vendor.
    - `hw: battery: backend treble (...)` followed by `battery: on: the health HAL ...` (or discovered `power_supply`).
    - `hw: backlight: backend treble (...)` followed by `brightness: panel on: /sys/class/.../brightness`.
    - `hw: camera: backend treble (...)` and `hal: using camera provider ...` (when non-`internal/0`).
    - `hw: wifi: backend treble (...)` and `wifi: treble: discovered primary STA interface ...` (when non-`wlan0`).
    - `gpu: treble probe: <accel> (udmabuf=..., dma_heap=..., composer=..., allocator=...) -> ...` when falling back to 2D
      or running with `hw-backend=treble`.
  - **Expected proof lines on S24 Ultra (default config, no `hw-backend` set)**:
    - Identical to `main`: `hw: <bridge>: backend samsung (the default)` everywhere, `gpu: 3D` via KGSL, `pen=auto`,
      `encoder=auto`, no `treble probe` overhead.
