# Galaxy Z Flip6 (SM-F741, b6q, SM8650)

Port record for the Galaxy Z Flip6, from the probe run on the owner's SM-F741B on 2026-12-08
(`tools/probe/s25-probe.sh`, output `oneios-s25-probe-20261208-102445`). Marks as in docs/s25.md:
[F] read on the phone, [I] inferred, [U] unknown until a phone run shows it.

## Device

| Fact | Value |
|---|---|
| Model / codename | SM-F741B / b6q [F] |
| SoC / platform | SM8650 / pineapple [F] |
| Firmware | F741BXXU4EZJC, Android 17, One UI 9, vendor API 34 [F] |
| Kernel | 6.1.162-android14-11-34343818 (the S24 Ultra record's build), 4 KiB pages, VA 39 bit [F] |
| Root | KernelSU (probe ran as uid=0, `u:r:ksu:s0`), SELinux Enforcing [F] |
| RAM | 12 GB (MemTotal 11381276 kB) [F] |
| CPU | Cortex-X4 x1 (3.40 GHz) / A720 x5 / A520 x2 — the SM8650 topology [F] |
| GPU | Adreno 750 v2, max 1000 MHz, /dev/kgsl-3d0, /dev/udmabuf (CONFIG_UDMABUF=y) [F] |

## Verdict

The Flip6 is the closest unported phone to the home device: same SoC, GPU, kernel build and CPU
topology as the Galaxy S24 Ultra. The runtime side needs no new driver work on paper — the KGSL /
drm2kgsl path, the XNU hosted kernel and the bridges are all SoC-level. The open questions are the
foldable parts: the main panel's DRM takeover, the two touchscreens, and the lid.

## Probe -> decision

| Probe fact | Decision |
|---|---|
| SM-F741 / b6q / SM8650 / pineapple [F] | New host row `galaxy-flip6` (models SM-F741, devices b6q) in host_device.rs; without it the phone only matched the S24 Ultra row by SoC |
| Main panel DSI-1: 1080x2640 command mode, 120/96/60/48/30/24/10 Hz [F] | `panel-fallback=1080x2640@120` |
| Cover panel DSI-2: 720x748@60 [F] | Not a target; nothing points at it |
| sec_touchscreen (event8, main), sec_touchscreen2 (event11, cover), `flip` lid switch (event6) [F] | Touch bridge must take the main device only — [U] which it picks until a phone run |
| No S Pen [F] | No `pen=` default (pen stays off) |
| Adreno 750 v2, udmabuf present [F] | gpu=auto (drm2kgsl), no new GPU model |
| 12 GB RAM [F] | `ram-session-reserve=2048M` (the S24 Ultra's value) |
| Takeover untested on a foldable | `takeover: false`, hosted sessions only for the first port |
| Thermal trips, encoder path, backlight cap | Not set — [U] until measured (panel0-backlight max 12750 [F]) |

## What a phone run must show

1. The upstream OneOS app offers the iOS card from this repo's device manifest. This backport
   does not change the companion app source or pin.
2. A hosted session reaching the iOS lock screen on the main panel, touch answering.
3. Volume Up + Volume Down returning to One UI in place.
