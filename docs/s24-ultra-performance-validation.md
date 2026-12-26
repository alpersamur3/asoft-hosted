# Galaxy S24 Ultra performance candidate

This runtime-only candidate responds to the [SM-S928U report #172](https://github.com/akshaynexus/OneiOS/issues/172)
and separate SM-S928B captures. It does not change the guest's resolution, refresh-rate selection, CPU topology,
GPU clock settings, locked RAM, or thermal/return safeguards. Host tests are not a phone result.

## Evidence and scope

- The SM-S928U ran 1080x2340 SHM at 120 Hz on v0.1.68 and was charging; its case sensor reached 51.7 C. In a static
  window the helper posted none of 272 received frames, yet still spent a mean 3.8 ms reading each source frame.
- The SM-S928B ran native 1440x3120 DRM at 120 Hz on v0.1.69 and was discharging; its case sensor reached 53.2 C.
  There were periods of nearly full host CPU utilization, and the later run reached up to 194 task trims per minute.
  These are separate workloads, not a controlled SHM-vs-DRM or charging A/B.
- Both phones logged far more incoming continuous motion samples than guest reports. On the two known models, compare
  requested and actual sensor rate and guest delivery rather than assuming the received rate matches the configured rate.
  Set `s24-motion-coalesce=0` in the session configuration to restore per-event delivery without turning sensors off.

## Latest SM-S928U log and current main (2026-12-09)

The [SM-S928U issue #172 bundle](https://github.com/akshaynexus/OneiOS/issues/172) was captured on OneOS 0.5.146 and
runtime 0.1.68, before the current main fixes:

- The helper read the panel as 1080x2340 at 120 Hz. Its native-mode request failed because Android 17 exposes the
  `setDesiredDisplayModeSpecs` array overload; the display stayed at 1080x2340. Main commit
  [`b28a3080`](https://github.com/akshaynexus/OneiOS/commit/b28a3080664382dfda7ef4e4cced0f7cea7a06a0) adds that
  overload and synchronizes the layer geometry. Confirm the new runtime's `control/display.log` says the native mode
  is active before comparing native-resolution performance.
- Two active windows reported 42.9 and 46.1 guest frames/s even though the panel reported 120 Hz. A 120 Hz panel mode
  is not proof of 120 rendered or presented frames/s. The same capture reported 716% of 8 host CPU cores busy,
  `xnuhost` at 326%, SoC 94.6 C, case 50.9 C, battery 43.0 C, while charging. GPU policy was `hold` and every
  counted render frame ran at the top level, so this capture does not support raising Adreno clocks further.
- Current main includes the runtime work from [PR #173](https://github.com/akshaynexus/OneiOS/pull/173): less repeated
  display, audio and DRM handoff work; bounded mild-pressure reclaim; and coalesced continuous motion delivery on
  SM-S928B/U. The PR's host checks and synthetic display comparison passed, but there is no post-change phone
  temperature or frame-rate measurement yet. Treat the fixes as built-source changes until the updated runtime is
  booted and measured on the phone.
- The display-link hook matches AnimationKit targets through their class hierarchy. Its SpringBoard fallback is limited
  to unclassified links and now covers interactive range asks capped below 120 Hz plus legacy numeric requests from
  40 through 119 fps. Idle `10..120/10` and `15..120/15` links, fixed low-rate ranges, and known non-manager targets
  keep their requested rates. This closes a source-level gap in the 40 fps transition path; it still needs a phone boot
  showing the `interactive fallback` line and actual presented frames before the behavior is confirmed.

For a practical per-session choice in **OneOS → Switches → Display**:

- `display-resolution=balanced` with `display-hz=120` keeps 120 Hz while rendering at a lower resolution than native
  1440x3120. Compare it for heat while keeping refresh rate constant; record the actual guest resolution in each run.
- `display-resolution=balanced` with `display-hz=60` reduces both pixel rate and panel refresh for a cooler session.
- `display-resolution=native` with `display-hz=120` keeps the full sharpness and refresh, with the highest display
  workload of these choices.

These settings apply to the next session and do not change the device defaults. Keep the same resolution and refresh
in paired performance measurements; record actual presentations, CPU/GPU time, and thermal zones rather than the
selected panel rate alone.

Boot 15k/15l used `gpu-level=hold`, `gpu-anim-hold-ms=1200`, and `cpu-ui-hold-ms=250` (settling at 30.2 C case
and 3.8–4.3 ms GPU frame times). The SM-S928 Takeover profile keeps those usage-based ramping defaults (full
Adreno 750 1000 MHz during active frames/animations, releasing back to the KGSL governor at idle; full hardware
CPU clocks under `uclamp-rule=work` ramping up under load and to 0 at idle) alongside `oneios-fault-around=8`
(Boot 15k showed 5.1M user TLB fills/30s with `fault-around=0`), `thermal-cap-uclamp-max=640`, and
`thermal-cap-dwell-ms=30000` (keeping the 50 C case thermal safeguard without holding 43% CPU for 2 minutes).
A matching switch/runtime pair defaults to DRM with `gpu-kgsl-ui-rb=1` and `display-drm-gpu-blit=1` if supported;
Vulkan blit remains conditional on compatible buffers, with CPU fallback. Explicit `xnuhost.conf` or CLI settings
(`gpu-level=deadline`, `gpu-anim-hold-ms=0`, `cpu-ui-hold-ms=100`, etc.) always override.

## Run the comparison

1. Stage the candidate runtime against the same known image and guest plug-ins as the baseline. Record the device model,
   app, runtime, image, actual panel and guest dimensions and refresh, brightness, and starting case and battery
   temperatures. Compare each phone against itself, unplugged, from comparable ambient and starting temperatures.
2. Repeat cold start, then idle Home Screen, repeated swipes and Safari scrolls, YouTube Music with the display on then
   off, rotation and a clean in-place return to One UI. Also test a lock-screen wake and first input after idle. Keep
   the same display path, refresh and resolution in paired measurements, with 60 Hz first if heat makes 120 Hz unsafe.
   Stop and return to One UI if the case gets hot instead of waiting for a long sample.
3. On demand, run `oneios-tool phone cpu --trace 30 --out oneios-s24-scroll.pftrace` during matched scroll windows.
   Compare host CPU-seconds per action, per-vCPU trap breakdown, actual migrations and wake-to-run p95/p99. Use
   actual KMS retirement on DRM, or compositor presentations on SHM where available. A guest flush is not a panel
   presentation. Compare frame p95, first-touch response, dropped frames, and audio underruns.
4. Compare copied bytes versus submitted damage; check that orientation, first frames and missed buffers do not
   produce stale pixels. For memory compare unmaps, PTE bytes reclaimed, refault samples, Linux pressure stalls and
   guest jetsam; a Linux file-cache refault is not a OneiOS guest post-trim fault. Check measured thermal slope and
   energy under the same work instead of using the requested GPU tier as a power measurement.
5. Require a physical A/B on both models before tagging any S24 Ultra default change. Record unchanged/no improvement
   as such. Keep cold/normal/emergency memory cases and delayed display-consumer releases in the host checks.

The existing same-vCPU Mach IPC prototype is a benchmark, not an enabled scheduling policy. The independent
[AirPlay capture and streaming encoder investigation](../runtime/bridges/encoder/README.md) and the SM-S928U camera
pipeline failure are out of scope here. Do not infer a camera, AirPlay, rotation, or overheating fix from a clean
boot alone.

## Memory rollback and scope

The S24 Ultra profile uses budgeted reclaim only with fresh, low-stall host memory PSI and sufficient headroom
relative to the reserve. Healthy/mild-pressure sweeps prefer candidates with more reclaimable host PTEs and longer
idle time, then cap order count, reclaimed bytes, and the time before starting another order. A synchronous order
already in flight is not interrupted. The prior unpaced policy stays available for deep deficits, high swap-in or
stalls, and missing/stale samples. `ONEIOS_TRIM_PACING=0` restores the prior reclaim policy without disabling trim
or changing reserved or locked guest RAM. The sampled faults after a successful trim are temporal correlations,
not proof that the trim caused each fault.

Metal's current S24 Ultra cache bounds are already per-process: backboardd has a 96 MiB idle pool ceiling and a 48/12
MiB Turnip freed-buffer cache; SpringBoard has a 32 MiB idle ceiling; wallpaper/poster processes have a 4 MiB idle
ceiling and an 8/4 MiB freed-buffer cache; WebKit.GPU has a 48 MiB idle ceiling and a 32/8 MiB freed-buffer cache.
Poster buffers trim sooner because the wallpaper gallery previously caused a multi-process memory spike. These bounds
cap reusable cache memory; they cannot shrink live IOSurfaces still in use. The new surplus-idle cap is host-tested and
packaged in the RT source, but its own change notes mark it as not yet phone-booted. Confirm `OneiOS rt switches` and
the `GM` memory census after a sustained swipe / app-switch run before treating the cap as a measured S24 Ultra result.
Tightening it without a matched memory-pressure and frame-time run risks replacing retained memory with allocation
churn.

## Display scope

The SHM snapshot still validates and reads the source rows, since a producer rectangle can omit changes from
superseded frames. Once there is a full baseline, a byte-identical row skips the tile hashes. Changed rows still
use the existing tiles and fallback paths. The direct SHM and asynchronous DRM paths separately report producer
damage and actual work so the next optimization can distinguish bad producer damage from damage inflated by
buffer history. The AHB path skips unsignaled release fences rather than locking a compositor-owned slot;
when no slot can be acquired within the bounded wait, the existing separate window-buffer fallback remains.

There is no Samsung zero-copy or new scanout claim in this candidate. Direct-import and producer-damage
experiments must prove lifetime, both split-plane formats, and final image equivalence before replacing the
known-good copy. SSC batching and a same-vCPU IPC policy also remain separate phone-validated candidates.

## Playback and DRM handoff follow-up

PCM playback copies complete stereo frames directly into host-owned aligned storage. It no longer stages the
same payload in a second byte buffer, and doesn't copy inactive playback payloads. The software format, partial-frame
handling, and guest completion contract stay unchanged. Compare the audio period count, late periods and underruns
during the same track; less copying is not a claim of improved sound or cooler playback.

The DRM copy worker shares the blob's immutable segment metadata with the producer instead of allocating and copying
the entire list for each frame. This does not change who owns pixel memory, the frame-copy bandwidth, fence timing,
the worker count, or the guest's rendering workload. Verify queue overflow, completion, resource unref, and return
to One UI alongside frame pacing. Both changes reduce host work per operation, not clock limits or peak panel rate.

## Medium-use acceptance target: SoC, not case

Target 30–40 °C on the **SoC** sensor during medium use, at native 1440x3120 on the 120 Hz DRM
path, with at least 100 presented frames per second during active scrolling after warm-up. This is
a validation goal, not a throttle point, a forecast, or a reason to change the thermal safeguards.
The earlier SM-S928B capture reached a sampled 97.3 °C SoC and 53.2 °C case, and peaked at 101.8
presented FPS in a roughly 10-second window. It does not establish sustained FPS. The owner's 33 °C
spot reading is a reference, not a matched medium-use baseline.

- Start with the same phone unplugged, same ambient and brightness, and a comparable starting SoC
  temperature. In One UI and in the guest, run a matched sequence (continuous YouTube Music
  playback and repeatable scrolling on the same page). Record the thermal-zone names and values
  in both sessions; compare the same SoC zones, not a One UI battery reading against a guest
  hottest-CPU-zone reading. Record case and battery separately.
- Use the steady portion of a 15-minute run if the phone stays comfortable; otherwise return to
  One UI and record the run as stopped, not a pass. Record median, p95, and sampled maximum SoC
  temperatures, and state the sampling interval; the 30-second load log can miss brief spikes.
- For active scrolling, report actual completed KMS presentations with 10-second rolling windows
  and p99 inter-present gaps (goal no more than 16.7 ms). Do not count idle, static playback, a
  guest flush, or the selected panel refresh as a new frame. Report the worst fully active window
  as well as the best. A peak over 100 FPS is not a pass.
- To locate the next fix, compare CPU time, GPU/fence wait, queue time and copy time, alongside
  case and SoC trends. Keep resolution, refresh, CPU topology and thermal controls unchanged while
  testing a work-reduction change. If One UI itself exceeds 40 °C on the same sensor and workload,
  record that rather than re-labeling the result or trying to force the guest below it with caps.

Compare the new `display: DRM stages` line with the KMS retire report. It separates mailbox
age, waiting for the writer and a reusable buffer, the pixel copy itself, and post-to-prepared
time. Preparation is not presentation. Packed full-width 8-bit fallback rows use one bulk copy;
cropped, padded and HDR frames retain their existing paths. This does not claim zero-copy or
fewer bytes on the main asynchronous blob path. Virtio-net TX skips the unused guest header
and uses MTU-sized scratch for normal traffic; the jumbo control-frame filter remains in place.
The adaptive spin calculation also keeps its kernel-turn timing local and stores the previous
user-turn timing with its owning vCPU instead of using adjacent shared slots. This does not
change spin thresholds, wakeups, or CPU placement.
