# Native-display benchmarks

Build `oneios-tool`. Use an explicitly selected S24 Ultra, the same native 1440 × 3120 at 120 Hz, brightness, ambient temperature, network, charging state, page and app content for each build. Start close to the same case temperature. Do not change thermal protections.

```sh
oneios-tool phone --serial SERIAL benchmark run out/bench-lock lock-wake --boot
oneios-tool phone --serial SERIAL benchmark run out/bench-idle idle --boot
oneios-tool phone --serial SERIAL benchmark run out/bench-safari safari X Y
oneios-tool phone --serial SERIAL benchmark run out/bench-apps apps X1 Y1 X2 Y2
oneios-tool phone --serial SERIAL benchmark run out/bench-audio audio PLAY_X PLAY_Y
oneios-tool phone benchmark report xnuhost.log
oneios-tool phone benchmark report xnuhost.log scroll 120.0 180.0 apps 190.0 250.0
```

`--boot` starts a verified staged guest for idle or lock/wake, only at 38°C case or cooler, and requests and verifies One UI restoration on exit. Runs stop above 40°C. Other phases require a running guest and a known portrait initial screen: Safari and apps start on Home, and Safari must have the test page preloaded. Audio starts on the prepared Safari page. Coordinates are screen percentages. Use the actual built command; no shell wrappers.

The report uses confirmed KMS flips and reported window durations. It excludes partial windows. Its p99 is the worst included window, not pooled. Static, locked and mixed runs are not sustained-motion FPS. Proving no skipped refreshes requires per-frame active-workload timestamps. Native 120 Hz is not proof of 120 FPS.

Keep raw run artifacts private. Never upload raw device logs without redaction.

## S24 Ultra: 1080×2340 guest render at 120 Hz

This is a separate comparison from the generic native 1440×3120 protocol above. Keep the **guest framebuffer at
1080×2340 and the S24 Ultra panel in its native 1440×3120 mode at 120 Hz in both baseline and candidate runs**. This
measures the requested 1080×2340 guest render; a 720p guest image stretched to fill the screen is a separate, opt-in
performance mode and is not a resolution fix or a passing result for this comparison.

DMA-BUF scanout is outside this change. The current `display=drm` path copies guest pixels into panel-sized DRM dumb
buffers; `runtime/xnuhost/src/display.rs` has no imported DMA-BUF scanout or RMFB ioctl path. The S25 capture with zero
DMA-BUF frames therefore does not validate such a path. Keep any DMA-BUF scanout implementation separate until a
compatible device reports successful scanned-out frames. If that code is added later, DRM's RMFB ioctl number is
`0xAF`; `0xBB` is CURSOR2.

Use DRM for both runs when evaluating the KMS `SETCRTC` fallback. Hold the display backend and selected presentation
path (`atomic`, `PAGE_FLIP`, or `SETCRTC`) constant; if the selected path differs, the runs do not isolate the candidate
change. Keep the image and guest plug-in hashes the same; the candidate runtime should be the only changed component.
Keep the app, preloaded page, scroll sequence and coordinates, brightness, network state, unplugged charging state,
ambient temperature, and thermal configuration identical. Start each run at comparable case, SoC, and battery
temperatures, and allow the phone to cool back to those temperatures between runs. Do not disable or change thermal
protections. The existing benchmark guard starts `--boot` runs only at 38°C case temperature or cooler and stops runs
above 40°C.

The session config keys `width`, `height`, `hz`, and `display` are accepted by `phone conf set`. For this comparison,
the intended values are `display=drm width=1080 height=2340 hz=120`; apply the same values for baseline and candidate.
For example, the documented command shape is:

```sh
oneios-tool phone --serial SERIAL conf set display=drm width=1080 height=2340 hz=120
oneios-tool phone --serial SERIAL conf show
oneios-tool phone --serial SERIAL sums
oneios-tool phone --serial SERIAL benchmark run out/s24-1080-baseline safari X Y
oneios-tool phone --serial SERIAL log --save out/s24-1080-baseline/xnuhost.log
oneios-tool phone benchmark report out/s24-1080-baseline/xnuhost.log
oneios-tool phone --serial SERIAL benchmark run out/s24-1080-candidate safari X Y
oneios-tool phone --serial SERIAL log --save out/s24-1080-candidate/xnuhost.log
oneios-tool phone benchmark report out/s24-1080-candidate/xnuhost.log
```

Use the same Safari page and coordinates for both active-scroll runs. Record the actual modes and selected paths, not
just the requested config: `xnuhost.log` must report `display: KMS 1440x3120@120` and `display: drm, guest frame
1080x2340 at 120 Hz`. The periodic `display: 10 s: KMS ... by mode set` line identifies the legacy `SETCRTC` path.
`SETCRTC` and `DIRTYFB` have no confirmed flip count, so their `completed` counters are not proof of panel presentations
and the benchmark report cannot establish their FPS. For a presentation-rate A/B, use the same DRM path with flip events
or signalled out-fences in both runs; evaluate the `SETCRTC` centering/scaling fallback separately and do not infer its
FPS from the mode-set counters. The benchmark report excludes partial windows. The panel's 120 Hz mode and the guest's
configured 120 Hz are not by themselves proof of 120 presented frames per second. Compare active-workload frame timing,
CPU traces (`oneios-tool phone cpu --trace 30 --out ...`), GPU/fence timing, and `thermal: 30 s:` SoC, case, and
battery readings across the matched runs.

No benchmark was run for this update: `adb devices -l` listed no connected phone, and the prescribed build host
(`ssh -o BatchMode=yes -o ConnectTimeout=7 akshay@100.76.16.53 exit`) timed out.

## Safari background audio

Use the phone speaker, disconnect AirPlay and Bluetooth, and use the same page and account as on stock iOS. Test owned/unprotected AAC or the included `scripts/phone/safari-audio-control.html` fixture before YouTube Music. The fixture uses a standard media element, makes no network requests and logs play/pause and visibility locally. For YouTube Music use an account and playback mode that support background playback on stock iOS.

Test foreground, Home and Lock separately. Compare timestamps, audibility, WebKit playback state, media assertions and host PCM totals; host frames alone do not prove the audio was audible. Compare case, SoC and battery readings separately. A stopped run or missing measurement is not a pass.
