# Xiaomi Mi A3 (`laurel_sprout`, Qualcomm SM6125) — Project Treble Bring-Up

> **Status (2026-11-30): phone-booted (standalone Treble, full CPU + 3,840 MiB locked RAM + `A64T` v1 runtime table).**
> The stock iOS 27.0.1 (`24A446`, arm64e) image set boots on the Mi A3 in standalone Project Treble mode (Android
> framework + HWC stopped via `scripts/phone/treble-standalone.sh`) through `non-pac-emu`, the `A64T` v1 runtime patch
> table (`oneios-tool a64 lower --runtime-table`), in-stub scalar FP16/LSE emulation, and direct DRM/KMS scanout
> (`720x1560@60`) to backboardd's first frames (`guest ready: first frame (it has content)` at **+234 s**, down from
> +484 s), with **3,840 MiB fixed locked RAM (`mlock`, 0 MiB swapped)**, all **8 Kryo 260 cores (`4 E + 4 P`)** at top
> clocks, and AMFI enforcing. Not yet: the lock screen (still on the boot screen while first-boot daemons settle under
> CPU composition), and 3D Metal (the stock 4.14.357 kernel has no `/dev/udmabuf` or `KGSL_MEMFLAGS_VBO`). Section 7
> records every boot, fault, and verified fix.

The **Xiaomi Mi A3** (`laurel_sprout`, Snapdragon 665 / `SM6125` / `trinket`) is OneiOS's **first non-Samsung Project
Treble test device**. Its hardware facts come from the `laurel-sprout` branch of `akshaynexus/iOSPlus10` (`b2ffcac`,
`docs/laurel_sprout/`), while its OneiOS host profile lives in:

- Host device table row (`xiaomi-mi-a3`): [`runtime/bridges/hw/host_device.rs`](../runtime/bridges/hw/host_device.rs)
  and [`tools/oneios-tool/crates/oneios-phone/src/host.rs`](../tools/oneios-tool/crates/oneios-phone/src/host.rs)
- Host profile record: [`profiles/host-xiaomi-mi-a3-sm6125.toml`](../profiles/host-xiaomi-mi-a3-sm6125.toml)
- Project Treble architecture & capability probes: [`docs/treble.md`](treble.md)

## 1. Why the Mi A3 for Project Treble Bring-Up

1. **First non-Samsung host row**: exercises `hw-backend=treble` + `hw-backend-fallback=1` by default without altering
   any Galaxy S24 Ultra (`galaxy-s24-ultra`) or Samsung default.
2. **Legacy 4.14 HIDL vendor**: runs LineageOS 24 atop a downstream Linux 4.14 kernel with legacy HIDL VINTF manifests
   (`/dev/hwbinder`), testing Treble fallback paths (`panel0-backlight`, generic evdev touch/keys, thermal zones,
   `power_supply`, HIDL Bluetooth/camera reporting).
3. **Safe A/B dual-boot testbench**: unlocked bootloader (`verifiedbootstate=orange`) with A/B slots (active `_b` on
   stock / dual-boot Android on `_a`), and standard PM6125 PON + GPIO 5 side keys that OneiOS never grabs so the way
   back to Android always works.

## 2. Verified Hardware Summary

Marks: **[F]** from `akshaynexus/iOSPlus10` (`laurel-sprout` `b2ffcac`), **[I]** inferred, **[U]** unknown until
measured on the phone under OneiOS.

| Subsystem | Hardware / Fact | OneiOS Handling |
|---|---|---|
| **Identity** | Model `Mi A3`, device `laurel_sprout`, SoC `SM6125` (Snapdragon 665 / `Trinket`), board platform `trinket` [F] | Matched by `Mi A3`, `laurel_sprout`, `SM6125`/`Trinket`, or `trinket` (tolerates empty `ro.soc.model` common on 4.14 LineageOS builds). |
| **CPUs & ISA** | 4× Kryo 260 Gold (`0x51AF8002`, Cortex-A73 class) + 4× Kryo 260 Silver (`0x51AF8014`, Cortex-A53 class) [F]. `/proc/cpuinfo` `Features: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid` — **ARMv8.0 only: NO PAC (`paca`/`pacg`), NO LSE (`atomics`), NO RCpc (`lrcpc`), NO PAN** [F] | `bridgectl treble` (`probe_cpu_isa`) reports `cpu isa: armv8.0 (pac=no, lse=no, rcpc=no) -> no hardware PAC; needs arm64 iOS (e.g. iOS 16.5 20F66) or PAC-lowered userland`. See section 3 below. |
| **RAM** | 6 GB (`MemTotal 5738336 kB`) [F] | Fixed, locked RAM (`ram-giveback=0`, prefault, `mlock`) via `ram=auto`; never swapped. |
| **Display & Backlight** | 720×1560 @ 60 Hz, 320 dpi (`@2x` scale = 360×780 pt), Samsung `s6e8fco` or GVO `r692a9` AMOLED, DCS backlight max `2047`, waterdrop notch 179.2×53 px (corners 75 px) [F] | Row defaults: `panel-fallback=720x1560@60`, `width=720`, `height=1560`, `scale=2`, `hz=60`, `ONEIOS_BRIGHT_MAX=2047`. |
| **GPU** | Adreno 610 v1 (`/dev/kgsl-3d0`, `chipid 0x06010000`, `a610`, 320–950 MHz, no GMU) [F]. Downstream 4.14 kernels typically omit `/dev/udmabuf` [I] | `gpu=auto`, `astc=0`. When `/dev/udmabuf` is absent, `probe_gpu` explicitly reports `no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available` and xnuhost runs cleanly in 2D. |
| **Touch & Side Keys** | Goodix GT9883 or FocalTech FT3518 evdev touchscreen (non-Samsung); PM6125 PON / GPIO 5 side keys [F] | Generic evdev capability lookup (`INPUT_PROP_DIRECT` + `BTN_TOUCH` + `ABS_MT_*`). Side keys (`KEY_POWER`, `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`) are unconditionally `never_grab = true` (`takeover: false`). |
| **Wi-Fi / Bluetooth** | Qualcomm WCN3990 [F] | Treble STA interface discovery (`wlan0`) + HIDL Bluetooth probe (`hci_hidl.rs`). Status in an active session: [U]. |
| **Audio** | MAX98927 speaker amp + WCD937x codec [F] | Android NDK AAudio (`oneios-audio`) + MediaCodec (`oneios-encoder`). Status on Mi A3: [U]. |
| **Power & Haptics** | PMI632 smb5 charger & LDO ERM vibrator [F] | `hw-backend=treble`, `hw-backend-fallback=1` (generic `power_supply` + HIDL/evdev vibrator fallback). Status on Mi A3: [U]. |
| **Camera** | Qualcomm CAMSS gen1 (legacy HIDL `ICameraProvider`) [F] | Reported by `bridgectl treble` as HIDL fallback (`degraded` until a HIDL camera bridge exists). |
| **Android Vendor** | LineageOS 24 on 4.14 kernel, legacy HIDL vendor HALs, unlocked bootloader (`verifiedbootstate=orange`), A/B slots (`_b` stock / `_a` dual-boot) [F] | `return-graceful-ms=4000` so guest `logd` flushes logs to the Data store on return. |

## 3. ARMv8.0 iOS Image Guidance (No Hardware PAC)

Stock **iOS 27 (`24A446`, `iPhone18,2`)** ships an **`arm64e`** userland compiled with ARMv8.3 Pointer Authentication
(`paca`/`pacg`), LSE atomics (`atomics`), and RCpc (`lrcpc`). Because the Mi A3's Kryo 260 cores are **ARMv8.0 only**
(no hardware PAC), unmodified `arm64e` binaries trap (`SIGILL`) on PAC instructions that are not NOP-space encodings
(or fail authentication checks) unless either:

1. **Start with plain `arm64` iOS 16.5 (`20F66`, `iPhone10,3`) — recommended first boot**:
   Use [`profiles/ios-16.5-a56.toml`](../profiles/ios-16.5-a56.toml), whose OS, SystemOS, and AppOS userland is pure
   `arm64` (A11 / `T8015`, no PAC required), paired with the hosted kernel collection. This exercises the full
   `xnuhost` + Project Treble bridge stack on the Mi A3 without hitting missing-PAC traps in userland.
2. **PAC-lowered `arm64e` userland (future research)**:
   Running `arm64e` iOS 27 on ARMv8.0 hosts requires lowering/stripping non-NOP PAC instructions and LSE/RCpc encodings
   in the dyld shared cache and executables (similar to the no-PAC research noted in `iOSPlus10` / `UniXNU-zeta`):
   offline as `oneios-tool a64 lower` ([a64-lowering.md](a64-lowering.md), host-tested only), or at run time with the
   stock image as `non-pac-emu` (xnuhost rewrites and emulation), the route the phone boots of section 7 took.

## 4. Bring-Up and Read-Only Verification Commands

All diagnostic commands below are **strictly read-only** and safe to run while LineageOS is running.

### On the Mi A3 (via `adb` / root shell)

```sh
# 1. Verify host identity, KGSL chipid, udmabuf, and CPU count
adb push scripts/port/verify-host.sh /data/local/tmp/verify-host.sh
adb shell su -c 'sh /data/local/tmp/verify-host.sh'

# 2. Check host detection from the Mac/PC using oneios-tool
oneios-tool phone status

# 3. Capture read-only hardware + VINTF snapshot (including treble.txt)
oneios-tool phone hw --out out/mi-a3-hw

# 4. Run the full Project Treble capability, CPU ISA, power, input, and HAL readiness probe
adb push <STAGE>/bin/bridgectl /data/local/tmp/bridgectl
adb shell su -c '/data/local/tmp/bridgectl host'
adb shell su -c '/data/local/tmp/bridgectl treble'
```

### Offline Replay on a PC (using a captured snapshot)

```sh
ONEIOS_HOST_PROPS=out/mi-a3-hw/props.txt \
ONEIOS_HOST_ROOT=out/mi-a3-hw/root \
cargo run --manifest-path runtime/Cargo.toml --bin bridgectl -- treble
```

### Session Defaults Applied Automatically by `xnuhost`

When `xnuhost` detects the Mi A3 (`host-device=auto`, the default), it applies the `xiaomi-mi-a3` row automatically:

```ini
gpu=auto
panel-fallback=720x1560@60
width=720
height=1560
scale=2
hz=60
return-graceful-ms=4000
astc=0
hw-backend=treble
hw-backend-fallback=1
# plus environment default: ONEIOS_BRIGHT_MAX=2047
```

Any explicit setting in `/data/local/tmp/oneios/config/xnuhost.conf` (via `oneios-tool phone conf set ...`) or on the
command line overrides the table row.

## 5. Expected Phone Proof Lines

When first run on the physical Mi A3, verify these proof lines:

- **`scripts/port/verify-host.sh`**:
  - `host: model=Mi A3 device=laurel_sprout soc=... board=trinket`
  - `verify-host: profile ok (xiaomi-mi-a3)`
  - `kgsl chipid: 0x06010000` (or hex equivalent)
  - `cpus: 8`
- **`oneios-tool phone status`**:
  - `host: xiaomi-mi-a3 (Xiaomi Mi A3 (laurel_sprout, SM6125)), matched by ro.product.model=Mi A3; defaults: gpu=auto, panel-fallback=720x1560@60, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, hw-backend=treble, hw-backend-fallback=1, ONEIOS_BRIGHT_MAX=2047`
- **`bridgectl treble`**:
  - `host: xiaomi-mi-a3 (matched by ...)`
  - `treble: recommended hw-backend=treble (gpu=auto)`
  - `cpu isa: armv8.0 (pac=no, lse=no, rcpc=no) -> no hardware PAC; needs arm64 iOS (e.g. iOS 16.5 20F66) or PAC-lowered userland`
  - `backlight: /sys/class/backlight/panel0-backlight/brightness (max_brightness=2047, class=backlight)`
  - `gpu: kgsl-adreno (udmabuf=no, ...) -> no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available`
    (or `udmabuf=yes ... -> 3D via drm2kgsl + Turnip` if a custom kernel enables `CONFIG_UDMABUF`)
  - `input: ... (touch=1, ..., side_keys=... [never_grab], ...)` with `qpnp_pon` / `gpio-keys` marked `[never_grab]`
  - `treble host-hal: ready` (or `degraded` if optional audio/camera paths differ)
- **`xnuhost.log`** (first real boot with an `arm64` image):
  - `host: xiaomi-mi-a3 (Xiaomi Mi A3 (laurel_sprout, SM6125)), matched by ...`
  - `hw: <bridge>: backend treble (hw-backend=treble)` across bridges (with `falling back to samsung` where a legacy
    4.14 HIDL vendor lacks an AIDL service, thanks to `hw-backend-fallback=1`)
  - `gpu: treble probe: kgsl-adreno (udmabuf=no, ...) -> no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available`
  - `brightness: panel on: /sys/class/backlight/panel0-backlight/brightness` (capped at `2047`)
- **`xnuhost.log` with the stock `arm64e` iOS 27 and `non-pac-emu`** (seen on the phone 2026-11-30, section 7):
  - `non-pac-emu: on (host lacks hardware PAC; ...)`, `non-pac-emu: kernel LSE stub pool 4 MiB at ...`
  - `gpu: 2D: oneios-gpu-metal=0: no Metal accelerator; CoreAnimation composites on the CPU`
  - every 60 s: `non-pac-emu: 60 s: +N emulated (...), +H Mach-O header pages kept as signed, +S pages of signed
    headers given Apple's words back` (and `+F fp16`); no `not emulated` line, no
    `Launch Constraint Violation (enforcing)` line
  - with the 2026-12-01 runtime (not booted yet): also `+N stub-fast (+P pac, +L lse, +R rcpc, +F fp16; sample pc ..
    insn ..)` (traps the task stub answered itself) and `+D dsc-header pages lowered` (section 7, last part)
  - with the second 2026-12-01 runtime (not booted yet): `stub-fast` ends with `; by last pc +A fips, +B dsc, +C exec
    header, +D other)`, and `pages of signed headers given Apple's words back` is a few a minute (section 7, last part)
  - `oneios-hid: touch screen: 1 user client(s) on the event service: IOHIDEventServiceUserClient (pid N, backboardd)`
    and `oneios-display: framebuffer opened by backboardd[N]`

## 6. Host Test Coverage (Current)

- `runtime/bridges/hw/test_treble.rs`: `cpu_isa_probe_distinguishes_armv80_armv83_and_x86` and
  `synthetic_xiaomi_mi_a3_laurel_sprout_treble_integration` (empty `ro.soc.model`, ARMv8.0 no-PAC `/proc/cpuinfo`,
  4.14 KGSL without `/dev/udmabuf`, `panel0-backlight` max `2047`, legacy HIDL VINTF manifest, Goodix touch +
  `never_grab` side keys, S24 Ultra default invariance).
- `runtime/bridges/hw/test_hw_backend.rs`: `xiaomi-mi-a3` table entry, `host_names()`, matching by model/device/platform.
- `runtime/xnuhost/src/config/tests.rs`: `xiaomi-mi-a3` config merge and Treble backend resolution alongside S24 Ultra
  invariance.
- `tools/oneios-tool/crates/oneios-phone/src/host.rs`: mirrored table (`table_matches_the_bridges`), matching, and
  `phone status` host line.
- `scripts/port/test-verify-host.sh`: `Mi A3` / `laurel_sprout` with `SM6125`, `Trinket`, and empty `ro.soc.model` +
  `board=trinket`, plus refusal of mismatched SoC/board/device.
- `runtime/core/src/insn.rs` `signed_header_bytes_cover_load_commands_past_the_first_page` and
  `runtime/xnuhost/src/arm64_emu.rs` `pages_of_a_signed_header_range_keep_apples_words` and
  `code_past_a_one_page_header_is_lowered_and_named_in_the_stub_split` (section 7: the signed header range), `fp16_fmov_immediate_and_compare` (FEAT_FP16 scalar emulation).
- `runtime/xnuhost/src/config/tests.rs` `two_d_metal_off_adds_once_and_keeps_an_explicit_value` (no Metal accelerator
  in a 2D session); `runtime/xnuhost/src/sysreg.rs` `gic_and_sysreg` (PAC words are left to `emulate_kernel`).
- `runtime/bridges/cpu/test_cpu.rs` `cpu`: Xiaomi Mi A3 Kryo 260 Silver (`0x51af8014`, `part 0x801`, capacity `572`) +
  Kryo 260 Gold (`0x51af8002`, `part 0x800`, capacity `1024`) -> `4 E + 4 P` (preserving Oryon `part < 0x800` as all-P),
  and `Topology::core_ctl_mask()` detecting active Qualcomm `core_ctl` isolation (`enable=1`, `min_cpus < max_cpus`).

## 7. Phone bring-up of iOS 27 (`24A446`, arm64e) on the Mi A3 (2026-11-30)

The Mi A3 (`514dc63dc64d`, LineageOS 24, Linux 4.14.357, `adb root`, no `su`) runs the stock iOS 27.0.1 image set
(`os.img` of 2026-11-10, Apple's trust caches unchanged) and the hosted 24A446 kernel (`kernel.kc` `37b7dcc7a78b`) with
`non-pac-emu` active (the host has no PAC, LSE or RCpc; section 3, route 2, taken without lowering the image). Session
config (`phone conf push`): `host-device=xiaomi-mi-a3`, `hw-backend=treble`, `hw-backend-fallback=1`,
`non-pac-emu=1`, `ram=2G`. The session was started by hand with the runtime's `bin/xnuhost ... --cpus 4 --mode takeover`
and `bin/oneios-display --session ... --takeover --logical 720x1560 --hz 60 --format bgra` (no OneOS app on this phone:
`phone switch`/`phone return` need the fork's `oneios_root.sh`; xnuhost was stopped with SIGTERM, its graceful stop:
`xnuhost I exit 0`).

### What the ARMv8.0 path needed (each found in a phone log, fixed, then booted)

| Fault (proof lines) | Cause | Fix |
|---|---|---|
| `fts_ts` (event2) not taken as the touch screen (double-tap-to-wake keys) | the Treble input classifier read its key bits first | `treble_input.rs`: a direct-touch device with `ABS_MT_*` is `Touchscreen`, `never_grab`; touch 103-408 us after the scan on the phone |
| `xnuhost --selftest` failed `PAC` on a non-PAC host | the selftest demanded hardware PAC | `session/host.rs`: passes when `non-pac-emu` is active |
| 1.35 M user traps a minute; kernel LSE traps; FIPS POST failing | PAC/LSE/RCpc words trap on every execution | 1:1 rewrites at fixup (`insn::non_pac_one_word*`), kernel LSE stub pool, in-stub user emulation (LL/SC), libcorecrypto's FIPS `__TEXT` kept unrewritten: 22/22 `FIPSPOST_USER` in 7.07 s, 292-804 user traps a minute |
| launchd respawned `usermanagerd` (229 times), `searchd` (173), `keybagd` exited: `AMFI: Launch Constraint Violation (enforcing), error info: c[8]p[1]m[5]e[5], (in-tc-with-constraint-category) launching proc[vc: 0 ...]`, then `exited with exit reason (namespace: 9 code: 0x1) - OS_REASON_EXEC`; SpringBoard and backboardd waited forever (`oneios-ubt` stacks: SpringBoard in `FBSystemShellInitialize` -> `-[RBSConnection _handshake]`, backboardd in `+[BSServicesConfiguration bootstrapConfiguration]` -> RunningBoardServices; runningboardd silent after `Cache loaded`, where the S24 Ultra's next asks usermanagerd for personas) | exec hashes a binary's header **and load commands** (its first 16 KiB signing page) from RAM at every exec. The non-PAC fixup skipped only a page that *starts* with the Mach-O magic; usermanagerd's load commands end at 4448 bytes and its `__text` starts at 4520 (keybagd 4416), in the second 4 KiB page, which got the rewrites after the first run. The first exec of each (`keybagd[12]`, `usermanagerd[13]`, launchd's early boot tasks) passed; every later exec found the hash wrong: `CS_VALID` lost (`vc: 0`) or the load refused | `insn::macho_signed_header_bytes` + `arm64_emu::note_signed_header_run`: when a header page is mapped, the pages after it up to the end of its signed range get Apple's words back (the originals the fixup kept) and stay unrewritten (their traps are emulated). Lasting count: `+S pages of signed headers given Apple's words back` on the 60 s `non-pac-emu:` line. `sheng-no-lc=1` (the kernel's launch-constraint skip) was tried first: it removed the AMFI lines but not the exits, which proved the constraint failure was a symptom; it is **not** a default |
| backboardd opened the HID services and the framebuffer (+439 s, boot of 17:07 with the fix above, AMFI enforcing), then died of SIGILL: `non-pac-emu: word 0x1eee1001 at pc 0x199e23e60 ... is not emulated`, `sheng-exit: backboardd[63] status 0x4`; chronod then aborted in QuartzCore `query_displays` (`sheng-exc: chronod[105] exception type=0xa`), and launchd restarted backboardd in a loop | `0x1eee1001` is `fmov h1, #1.0` (FEAT_FP16, followed by `fcmp h0, h1`): QuartzCore's render path; the Kryo 260 has no FP16 (`Features: fp asimd ...`, no `fphp`) | `arm64_emu::emulate_fp16` on the trapped thread's saved state, the scalar FP16 family: `fmov Hd, #imm8`, `fcmp`/`fcmpe` (NZCV, FPSR.IOC), and (boot 3 met `0x1ee60128` = `fmov w8, h9` next) `fmov` between general registers and halves, `fmov`/`fabs`/`fneg`/`fsqrt`, the 2-source arithmetic with `fmaxnm`/`fminnm`, `fcsel`, `fmadd` and siblings, `scvtf`/`ucvtf`/`fcvtzs`/`fcvtzu`; computed in f64 and rounded to the nearest half (ties to even). Counted as `+N fp16` on the 60 s `non-pac-emu:` line |
| Metal clients got a device that refused every open (`oneios-gpu: the host offers no 3D` and `droidvm-gpu: Metal accelerator stage 5`, `oneios-gpu-report: ... refusals +1 (op 1 0xe00002c7)`) | the default boot arguments' `droidvm-gpu-metal=1` publishes the Adreno accelerator whatever the host offers | xnuhost adds `oneios-gpu-metal=0` when no renderer was opened (`config::two_d_metal_off`): `gpu: 2D: oneios-gpu-metal=0: no Metal accelerator; CoreAnimation composites on the CPU`. A 3D session (the S24 Ultra's default) never reaches it |

### Result (boot of 2026-11-30 17:31, all fixes above, AMFI enforcing, `xnuhost` sha256 `eba33865c736...`)

```
xnuhost I gpu: 2D: oneios-gpu-metal=0: no Metal accelerator; CoreAnimation composites on the CPU
guest     [Event: boot] Early boot complete. Continuing system boot.                        (+292 s)
guest     oneios-display: framebuffer opened by backboardd[63], type 0: status 0            (+438 s)
guest     oneios-display: swap 1 accepted (reason 0)
xnuhost I guest ready: first frame (it has content)                                       (+484 s)
oneios-display: first frame posted (720x1560 buffer, stride 768, format 5 BGRA_8888, ...; held 482.5 s for session/ready)
```

No `Launch Constraint Violation (enforcing)` line, no `not emulated` word, backboardd alive; `adb exec-out screencap`
shows iOS's Apple-logo boot screen on the panel. Open, in order:

- **The lock screen.** SpringBoard had not drawn it 2+ minutes after the first frame: the guest is CPU-bound
  (`oneios-cpu: backboardd 215%, lsd 165%, ...`; host `CPU 402% of 800`). xnuhost runs with `--cpus 4` on this
  8-core phone (the earlier helper's choice), every `mach_absolute_time` traps (`droidvm-timebase-hz=24000000` on a
  19.2 MHz counter: launchd's mach trap -3 about 10,000 times in 30 s), and backboardd composites on the CPU.
- **chronod** aborts once per start in QuartzCore `query_displays` (`abort` from `ensure_displays`, reached from
  SwiftUI's environment setup in ChronoKit): the widget renderer, not on the boot path; not looked into yet.
- **RAM:** `ram=2G` is held, not locked (`memory: ram=2048 MiB is more than this host can hold without swapping it
  (677 MiB fit)`): the row's headroom terms leave 677 MiB on this 6 GB phone. Owner rule: locked RAM; a fit for the
  Mi A3 is still to be worked out.

### Standalone Treble Boot + `A64T` v1 Runtime Table + Full CPU / Locked RAM (2026-11-30)

Running beside LineageOS (`oneios-display` + `--cpus 4`) leaves Android (`zygote`, `system_server`, `surfaceflinger`,
`vendor.hwcomposer-2-4`) holding ~2.5 GiB of RAM and `/dev/dri/card0`. To give iOS 27 the full Mi A3 hardware without
the OneOS app, use [`scripts/phone/treble-standalone.sh`](../scripts/phone/treble-standalone.sh):

```sh
# 1. Generate the A64T v1 runtime patch table from the extracted dyld shared cache (once, on build host):
oneios-tool a64 lower --cache out/ios27-cache/dyld_shared_cache_arm64e --runtime-table out/a64-patch-table-24A446.bin
adb push out/a64-patch-table-24A446.bin /data/local/tmp/oneios/config/a64-patch-table.bin

# 2. Stop Android framework + HWC, unlock all 8 CPU cores + KGSL clocks, reclaim cache, and boot iOS 27:
scripts/phone/treble-standalone.sh --serial <SER> start

# 3. Gracefully stop iOS (waiting for DRM release), restore CPU/GPU governors, core_ctl, HWC, and Android:
scripts/phone/treble-standalone.sh --serial <SER> stop
```

Fixes implemented from the `akshaynexus/iOSPlus10` (`laurel-sprout`) audit and live Mi A3 boots (all Treble-compliant
and scoped strictly to `non-pac-emu` / `xiaomi-mi-a3`, leaving Galaxy S24 Ultra and all Samsung defaults untouched):

1. **Runtime `A64T` v1 patch table (`oneios-a64` + `runtime/xnuhost/src/arm64_emu_table.rs`, `arm64_emu.rs`)**:
   precomputes 1,523,740 ARMv8.0 edits across 86,852 SHA-256-keyed code pages + 349 all-zero trampoline pages
   (353,248 words) covering LSE `bl`/stub sites, FP16 `fcmp`/`fcmpe`/`fmov-imm`, and `objc_msgSend` bucket-race guards
   without modifying Apple's sealed `os.img`/`systemos.img` or disabling AMFI. Reserving every subcache's 16 KiB-aligned
   header prefix (`lower.rs`) and skipping `dyld_v1 ` header pages (`user_text_fixup`) keeps dyld's `pread`/`mmap`
   preflight intact; skipping `MH_DYLIB_IN_CACHE` (`words[6] & 0x8000_0000`) and keying `signed_heads` per
   `(task_handle, va)` on `exec_map` only (with content-fingerprinted `protected_pas` eviction on recycled physical
   frames) prevents shared-cache trampoline pages from ever being rolled back or skipped.
2. **In-stub fast-path scalar FP16 + `FJCVTZS` (`runtime/xnuhost/stub/src/fp16.rs`, `main.rs`)**: freestanding
   integer-only scalar FP16 and `FJCVTZS` emulation inside the task stub's `SIGILL` handler (0 `fp16` traps reaching
   `xnuhost`), backed by ARMv8.1–v8.4 A13 ISA fallbacks (`runtime/xnuhost/src/arm64_emu_a13.rs`: `FCMA`, `FHM`,
   `DotProd`, `RDM`, `SHA3`, AdvSIMD FP16, `RCpc2`, `DIT`/`SB`).
3. **Kryo big.LITTLE classification (`runtime/bridges/cpu/topology.rs`)**: `Topology::read` previously treated every
   Qualcomm `implementer == 0x51` core as Oryon (no E cores), classifying Kryo 260 Silver (`part 0x801`, capacity `572`)
   as P cores beside Kryo 260 Gold (`part 0x800`, capacity `1024`). Only `part < 0x800` is Oryon; `part >= 0x800`
   (Kryo semi-custom cores) now resolves to `4 E + 4 P`.
4. **Qualcomm `core_ctl` single-core pin hijacking (`topology.rs` `core_ctl_mask`, `session/bridges.rs`)**: on 4.14
   Qualcomm kernels with `core_ctl/enable=1` and `min_cpus < max_cpus`, single-core `sched_setaffinity` pins get
   rewritten to `cpu0` by `core_ctl` isolation. `xnuhost` falls back to the cluster mask automatically when isolation is
   active, and `treble-standalone.sh start` also unlocks `min_cpus = max_cpus` (`4/4`) and `performance` governors
   (`1,804.8` / `2,016 MHz`), restoring them cleanly on `stop`.
5. **Mi A3 locked-RAM host defaults (`host_device.rs`, `profiles/host-xiaomi-mi-a3-sm6125.toml`)**:
   `ram-gpu-reserve=0`, `ram-tasks=200`, `ram-tasks-awake=100`, `ram-task-cost=2M`, `ram-session-reserve=512M`
   (`384M` in standalone mode), enabling fixed, locked `mlock` RAM with 0 MiB swapped out.

Verified live on the Mi A3 (`514dc63dc64d`, Android + `vendor.hwcomposer-2-4` stopped, `--display drm --cpus 8`,
`A64T` v1 table staged, `xnuhost` with all fixes above, AMFI enforcing):

```
xnuhost I memory: ram=auto: host MemTotal 5590 MiB, MemAvailable 4924 MiB; the guest gets 3840 MiB
xnuhost I memory: fixed RAM: held and locked; prefaulted 3840 of 3840 MiB, locked 3840 MiB (VmLck; host Mlocked 3844 MiB)
xnuhost I display: KMS 720x1560@60 on connector 28, crtc 89 (3 buffers: a frame is copied while the flip before it waits for its vblank)
xnuhost I non-pac-emu: loaded A64T patch table /data/local/tmp/oneios/config/a64-patch-table.bin (86852 hash pages, 1523740 edits, 349 zero-slack pages, 353248 zero words)
xnuhost I cpu: 4 E + 4 P vCPUs on the host's 4 E + 4 P cores; each vCPU and the iOS thread it runs on one core (cpu-pin=1)
guest     FIPSPOST_USER ... all tests PASSED (6842 ms)
guest     [Event: boot] Early boot complete. Continuing system boot.                      (+154 s, down from +292 s)
guest     oneios-display: framebuffer opened by backboardd[63], type 0: status 0          (+199 s, down from +438 s)
guest     oneios-display: swap 1 accepted / swap 2 accepted / swap 3 accepted
xnuhost I guest ready: first frame (it has content)                                       (+234 s, down from +484 s)
xnuhost I display: 10 s: KMS 56 frames by page flip, 0 flips later than 50 ms
xnuhost I tasks: 60 s: +127 made, +75 ended by the kernel, +0 died on their own, +0 fatal traps, +0 refused; live 147 (most 156)
xnuhost I non-pac-emu: 60 s: +2394 emulated (+2326 pac, +61 lse, +7 rcpc, +99 faults; total 739001), +1625 pages lowered from table (+56048 words, +8 zero-slack pages), +922 Mach-O header pages kept as signed, +208 pages of signed headers given Apple's words back
```

No `fp16` traps to `xnuhost`, no `not emulated` words, no `Launch Constraint Violation (enforcing)`, 0 jetsam kills,
0 MiB guest RAM swapped out (`3,840 MiB` locked). `oneios-tool phone pull-log` in standalone mode reported
`22756 entries, hangs 0, watchdog 0, xpc-timeouts 0, jetsam 0, audio started 1, haptics server up 1`.

### GPU: 3D Metal on stock 4.14 via KGSL SVM (`gpu3d_kgsl_svm`) + Zero-LineageOS Standalone Treble GSI (2026-12-01)

1. **Zero-LineageOS standalone Project Treble GSI (`scripts/treble/build-gsi.sh`, `oneios-treble.rc`, `oneios-treble-init.sh`)**:
   - Mirrors `boot_a`, `vendor_a`, `dtbo_a`, `vbmeta_a` (`flags=0x03`) to slot `_b` (leaving slot `_a` LineageOS
     100% untouched and slot `_b` unmarked for A/B rollback), clones `system_a -> system_b`, strips LineageOS
     framework/UI/apps/non-essential APEXes (**2.5 GiB -> 680 MiB**), removes `odsign.rc`/`netbpfload.rc` and patches
     their `init.rc` barriers (`odsign.key.done`, `odsign.verification.done`, `load-bpf-programs`, `derive_classpath`,
     `art_boot`) while preserving `trigger zygote-start` so Qualcomm's `init.qcom.usb.rc` sets up `/config` and USB
     gadget, stops `vendor.hwcomposer-2-4` and `vendor.usbgadget-hal`, binds `ffs.adb -> 4e00000.dwc3` directly via
     `sys.usb.configfs=1` for live root `adb` with zero Android framework, and launches `xnuhost` directly over
     unmodified `/vendor` Treble HALs.
2. **KGSL SVM 3D GPU fallback (`runtime/xnuhost/src/gpu3d_kgsl_svm.rs`, `docs/gpu.md` 2.4e)**:
   - On 4.14 kernels without `/dev/udmabuf` or `KGSL_MEMFLAGS_VBO`, `gpu3d::kgsl_open` automatically falls back to
     per-BO `KGSL_MEMFLAGS_USE_CPU_MAP` SVM allocations (`16 x 256 MiB` slices on Adreno 610v1, `chip 0x6010000`),
     enabling 3D Metal (`metal2vulkan-rt` + `libvulkan_freedreno.dylib`) without a custom kernel.
3. **24B156 APFS AB-BA deadlock fix (`kernel/patches/oneios-hosted/storage/OneiOSHostedDisk.cpp`, `OneiOSHostedStorage.cpp`)**
   and **OLED backlight/KMS visibility fix (`runtime/bridges/brightness/session.rs`, `runtime/xnuhost/src/display.rs`,
   `scripts/phone/treble-standalone.sh`)**:
   - Re-applies non-zero backlight after KMS modeset (`bl_scale=1024`, `panel0-backlight=1023/2047`) and fixes the
     `AppleAPFSContainer::start` vs `com_apple_filesystems_apfs::start` deadlock on iOS 27.2.1 (`24B156`).

Verified live on the Mi A3 (`514dc63dc64d`, zero-LineageOS slot `_b`, `ro.oneios.treble.standalone=1`, live root USB
`adb` at `uid=0`, iOS 27.2.1 `24B156`, `kernel.kc` `c31139639c84`, `A64T` v1 table, AMFI enforcing):

```
adbd is already running as root (slot=_b, ro.oneios.treble.standalone=1, UDC 4e00000.dwc3 configured)
xnuhost I memory: ram=auto: host MemTotal 5575 MiB, MemAvailable 5218 MiB; the guest gets 3840 MiB (mlock, 0 swap)
xnuhost I display: treble: connector 28 power: pre=[DPMS=0, bl_scale=1024] post=[DPMS=0, bl_scale=1024]
xnuhost I display: KMS 720x1560@60 on connector 28, crtc 89 (59 frames/10s, 0 late flips)
xnuhost I gpu: kgsl-svm on /dev/kgsl-3d0: chip 0x6010000 (gpu id 610), SVM 0x700000000 + 4.00 GiB (16 x 256 MiB slices)
guest     droidvm-gpu: Metal accelerator stage 5 status 0
guest     oneios-gpu-open: backboardd[65] AGXAccelerator type 0x4149 -> 0x0, AGXDeviceUserClient
guest     oneios-gpu-clients: cameracaptured 53+4 MiB, backboardd 82+9 MiB (0 refusals, 0 fence timeouts)
ioslog:   62704 entries (803 s), hangs 0, watchdog 0, xpc-timeouts 0, jetsam 0; SpringBoard[32] -> PosterBoard[308]
```

### Slow, unresponsive first boot of `24B156`: the in-stub `SIGILL` storm and shared-cache page 0 (2026-12-01)

**Evidence** (`out/logs/treble-mia3-0320/`: `xnuhost.log`, `summary.txt`, `ioslog/`; standalone slot `_b`, iOS 27.2.1
`24B156`, `A64T` table `86994 hash pages, 1568273 edits`, session still open at +8261 s):

- First frame at +222.9 s, but the phone stays slow and does not answer touch: `gestures: 262, 260 with no guest frame
  after the touch-down`. At +8253 s the host is still at `thermal: host CPU 324% (sys 292%)` with
  `oneios-cpu: lsd[124] 104%, backboardd[63] 60%` and `oneios-cpu-sys` near zero for both (the time is not in the
  guest kernel).
- xnuhost's own count of emulated traps is flat: `non-pac-emu: 60 s: +0 emulated (+0 pac, +0 lse, +0 rcpc, +11
  faults; total 737643)` from +1222 s on. Those counts only see traps that reach xnuhost; the task stub's own `SIGILL`
  handler (`emulate_in_stub`) answers PAC/LSE/RCpc/FP16 traps without telling anyone, and each costs a host signal
  delivery (host `sys` time). So the 292% `sys` is not visible in any line of that runtime.
- During boot the same line reported `+560`, `+792` and `+754 Mach-O header pages kept as signed` in the minutes ending at +202, +262 and +322 s. That runtime
  kept **every** page that starts with a Mach-O header unrewritten, including page 0 of each shared-cache dylib
  (`MH_DYLIB` + `MH_DYLIB_IN_CACHE`), where code starts right after the load commands. Every PAC word there
  (`retab`, `braa`, `autda`, ...) traps on every execution. Not measured: which of those pages lsd and backboardd hit
  hardest. `objc_msgSend` at `+0x800` of `libobjc.A.dylib` is what the previous agent's comment says; I did not check
  it against the `24B156` cache.
- What lsd does all session: it registers apps and plug-ins about 5 a minute until the end of the log (`ioslog.txt`:
  `container_set_code_signing_info_for_identifier: success` 793 times, and
  `container_operation_set_data_protection_block_invoke: error = 3→(72) UNSUPPORTED` 713 times, still 3-9 a minute at
  21:19-21:26 UTC). Each registration is ObjC-heavy work at about 12 s of a full core. A guess, not measured: the
  trapping page-0 code makes that work this slow. The `UNSUPPORTED` data-protection error is a separate open question.

**Fix (host-tested only, not booted):**

- Runtime (`runtime/xnuhost/src/arm64_emu.rs` `user_text_fixup`, `runtime/core/src/insn.rs`
  `dsc_dylib_header_end_word`): page 0 of a shared-cache dylib keeps its `mach_header_64` and load commands
  (`0..(32 + sizeofcmds) / 4`, xnuhost's `min_word_idx`) byte for byte, and gets its code past them lowered like any
  other page. `exec` never hashes a shared-cache dylib again, so this is safe. FIPS dylibs (`libcorecrypto*`) and
  standalone executables' signed header pages are still kept. A table page's edits are applied only if all of them are
  at or above `min_word_idx`.
- Table builder (`tools/oneios-tool/crates/oneios-a64/src/lower.rs` `lower_cache_runtime_table`): shared-cache dylib
  header pages are no longer excluded. Edits and LSE sites below the page's `min_word_idx` are dropped before
  planning, and a check refuses the build if one gets through. Trampolines still never land on any Mach-O header
  page. On `out/ios272-cache-24B156-full` the new run gives `dyld-cache dylib header pages: 103 lowered past load
  commands, 0 load-command words skipped`. The totals are `87099 hash pages, 1569293 edits, 304 zero-slack pages,
  304647 zero words`, against `86994 / 1568273 / 304 / 304540` in the table on the phone. The `24B156` cache's 1-word
  PAC rewrites are not in the table: xnuhost makes them itself, and with this fix that now includes page 0.
- New fields on the 60 s `non-pac-emu:` line, which stay on:
  - `+N stub-fast (+P pac, +L lse, +R rcpc, +F fp16; sample pc 0x... insn 0x...)` counts the traps the task stub
    answered itself, so the trap storm shows in the log. The sample is one recent trapping `pc` and word: look it up
    in the cache to find a page that still traps.
  - `+D dsc-header pages lowered` counts shared-cache dylib page 0s rewritten past their load commands.
  - What proves the fix on the phone: `+D` is non-zero during boot; `Mach-O header pages kept as signed` falls well
    below the `+560`..`+792` a minute seen before; `stub-fast` falls once the boot settles; `thermal:` `sys` falls; and
    `oneios-cpu` no longer shows `lsd` near 100% for hours.

**Compatibility:** the `A64T` format and version did not change. A table only matches a page by the SHA-256 of
Apple's page, and edits are checked word by word. An old table with the new xnuhost simply has no entry for those
pages: the runtime still lowers their 1-word PAC sites, and their LSE/FP16 sites still trap to the stub. A new table
with an old xnuhost is never looked up for header pages, which that runtime keeps unrewritten.

**Regenerate and stage the table** (on the build laptop, then from the machine with the phone on `adb`):

```sh
tools/oneios-tool/target/release/oneios-tool a64 lower \
  --cache out/ios272-cache-24B156-full/dyld_shared_cache_arm64e \
  --runtime-table out/a64-patch-table-24B156-dschdr.bin   # about 14 s on 20 cores
adb -s <SER> push out/a64-patch-table-24B156-dschdr.bin /data/local/tmp/oneios/config/a64-patch-table.bin
```

There is no `oneios-tool phone` command for the table yet; that is why the second line uses `adb`. Keep the old
table (`out/a64-patch-table-24B156.bin`, sha256 `57d0d6f27a1c...`) to put back. The new one built on 2026-12-01 is
sha256 `350a1d6bc401...`. The runtime change itself needs a new `xnuhost` and stub staged.

**Not covered yet: standalone executables.** `lsd` (`/usr/libexec/lsd`) and `backboardd` are not in the shared
cache. The table only covers them if `a64 lower --runtime-table` is also given `--macho PATH`, and the table on the
phone was built from `--cache` alone. Their 1-word PAC sites outside the header range exec hashes are still lowered
by xnuhost at fixup time. Their LSE/FP16 sites, and every word in that header range (`note_signed_header_run`:
`exec` hashes it again), still trap to the stub. There is no extracted `24B156` OS tree under `out/` on the build
laptop yet to pass as `--macho`.

### Standalone executables' `__text` kept as if exec hashed 16 KiB (2026-12-01, host-tested only, not booted)

**Seen** (boot of 2026-12-01 with the runtime above, `xnuhost.log`): SpringBoard and the first frame came twice as
fast, but the in-stub traps grew to 36-62 k a second, nearly all PAC, with host `thermal: sys` about 325% of 800:

```
non-pac-emu: 60 s: ... +2182050 stub-fast (+2027627 pac, +146656 lse, +7755 rcpc, +12 fp16; sample pc 0x102b02828 insn 0xd71f0a11), ... +194 Mach-O header pages kept as signed, +353 pages of signed headers given Apple's words back
non-pac-emu: 60 s: ... +3714752 stub-fast (+3590909 pac, ...; sample pc 0x1f294abe0 insn 0xd65f0fff), ... +90 Mach-O header pages kept as signed, +212 pages of signed headers given Apple's words back
non-pac-emu: 60 s: ... +3117612 stub-fast (+2856118 pac, ...; sample pc 0x10052afc4 insn 0xd65f0fff), ... +83 Mach-O header pages kept as signed, +163 pages of signed headers given Apple's words back
```

- `0x102b02828` (`braa x16, x17`, an `__auth_stubs` entry) and `0x10052afc4` (`retab`) are main-executable addresses
  at `+0x2828` and `+0x2fc4` of a 16 KiB-aligned image: the third 4 KiB page of the image, inside the 16 KiB "signed
  header run" that `note_signed_header_run` gave Apple's words back (`+163`..`+353` such pages a minute).
- `0x1f294abe0` is inside `preserving userland FIPS __TEXT 0x1f2948000..0x1f29fd000`: libcorecrypto, kept unrewritten
  on purpose for `cc_fips_test` (not changed here).

**Cause.** `insn::macho_signed_header_bytes` rounded `32 + sizeofcmds` up to 16 KiB (the code directory's page), on
the guess that exec hashes whole 16 KiB signing pages. The hosted kernel has 4 KiB pages and the native 4 KiB hash
cache (`CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`): `parse_machfile` reads `round_page(32 + sizeofcmds)` bytes with
`vn_rdwr` and `cs_validate_range` checks each 4 KiB page of that buffer on its own (`cs_validate_hash`,
`PAGE_SHIFT == 12` with a 16 KiB directory: the native 4 KiB hashes). Pages past `round_page(32 + sizeofcmds)` are
hashed only at their fault, through `0025`'s `hosted_text_original()`. So for an executable whose load commands fit in
page 0 (most), pages 1..3 of its `__text`, often its `__auth_stubs` (`braa` on every call into a dylib) and the
start of its code, were left unlowered for nothing. usermanagerd (load commands to 4448) still needs page 1: that is
what `round_page` in 4 KiB gives.

**Fix** (`runtime/core/src/insn.rs` `macho_signed_header_bytes`, `EXEC_HASH_PAGE_BYTES`,
`MAX_SIGNED_HEADER_PAGES`): the range is `32 + sizeofcmds` rounded up to 4 KiB. `note_signed_header_run` now records a
header only when its range passes page 0, and gives back only the pages exec hashes. Header page 0 is still kept whole
(exec hashes all of it), so `Mach-O header pages kept as signed` does not change. Only with `non-pac-emu` active; the
S24 Ultra never runs this code.

**Lasting tool** (`arm64_emu::stub_pc_region`, `note_stub_hits_at`, `task.rs` `collect_live_stub_stats`): the
`stub-fast` group of the 60 s line now ends with `; by last pc +A fips, +B dsc, +C exec header, +D other`. Each live
thread's in-stub traps of the minute are counted at the region of the `pc` it last trapped at: libcorecrypto's FIPS
`__TEXT`, the shared cache, a standalone image's exec-hashed header range, or anything else. It is a sample (a thread's
whole minute goes to its last `pc`; exited threads' traps are banked without a region), cheap (once a minute per live
thread). The `sample pc` is now the thread with the most traps in that minute, not the most since it started.

**Tests:** `insn::tests::signed_header_bytes_cover_load_commands_past_the_first_page` (4416 -> 8 KiB, 2000 -> 4 KiB,
4064/4065 at the edge), `arm64_emu::tests::pages_of_a_signed_header_range_keep_apples_words` (usermanagerd: page 1
kept, pages 2-3 lowered), `code_past_a_one_page_header_is_lowered_and_named_in_the_stub_split` (pages 1..3 of a
one-page header lowered: `braa x16, x17` -> `br x16`, `retab` -> `ret`; the region split),
`telemetry_formats_stub_fast_and_dsc_header_counts` (the line).

**What proves it on the phone** (not booted yet): `+S pages of signed headers given Apple's words back` falls from
`+163`..`+353` a minute to a few (only executables whose load commands pass 4 KiB); `stub-fast` falls well below
`+2`..`+3.7 M` a minute during SpringBoard's start, and `thermal:` `sys` with it; no `Launch Constraint Violation`,
no `OS_REASON_EXEC`, no `hosted cs: ... fails its hash` line (usermanagerd, keybagd and searchd still start again and
again). `by last pc` then says what is left: a large `fips` share is libcorecrypto (kept for `cc_fips_test`), a large
`exec header` share is code on header page 0 (would need the kernel to hash exec's header buffer with
`hosted_text_original()`'s words, a numbered kernel patch), a large `other` share is standalone LSE/FP16 words (the
table built with `--macho`).

**Not changed:** the table builder (`oneios-a64` `table::macho_signed_header_bytes`) still leaves 16 KiB of a
standalone Mach-O out of a `--macho` table, which is conservative (fewer edits, no wrong ones) and not on the phone.
