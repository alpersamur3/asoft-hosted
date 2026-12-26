# S25 Ultra performance backport: validation plan

This backport is based on the emiliauh OneiOS S25 Ultra fork, compared at
[`f1508a665`](https://github.com/emiliauh/OneiOS/commit/f1508a665fcb279fe7c9f3b97e514711423453cd).
These are independent renderer and runtime changes, not a new resolution
preset, CPU clock profile, or thermal policy. Do not compare a lower
resolution candidate to a higher resolution control.

## Use the right artifacts

Host tests cover the runtime logic. They do not rebuild or test the guest's
Metal binaries on a phone. Build the Adreno guest plug-in for the exact iOS
image under test using the repository's
[Metal plug-in workflow](../.github/workflows/metal-plugin.yml) or equivalent
local build. Use matching runtime, kernel, guest plug-in and manifests. The
stable release workflow reuses its pinned guest binaries; staging a new
runtime by itself does not test these Turnip source changes.

## Phone A/B

Start with Galaxy S25 Ultra, preferably the same SM-S938U the fork tested.
Use matched firmware, 24B156 image if applicable, Data store, and native
1440x3120 panel and guest resolution throughout. Record the distinct panel
refresh and guest presentation cadence. Start at native 60 Hz, then test
native 120 Hz only after a stable run and return path. Return immediately on
thermal or safety warnings; do not defeat platform limits.

1. Compare clean startup and GPU initialization, specifically whether the
   first frames submit and retire GPU work and whether the renderer reports
   any device creation failure. Keep cold and warm workload results separate.
2. Run repeatable scroll, animation, and rotation sequences, and report
   median and p95 frame intervals, confirmed presents, fence timeouts,
   fallback copies, and late frames, not only panel mode or peak FPS.
   Include video and a compute or shader workload if validating the guest
   plug-in.
3. Check host memory availability, trim counts, CPU scheduler calls where
   available, and case and battery temperatures. Include lock/unlock and a
   restart in the comparison, and verify the physical return chord works.
4. Recheck the base S25 and S25+ with their own native layout before
   extrapolating any Adreno 830 correctness or performance result. Keep
   S24 Ultra and S26 Ultra behavior unmodified unless a separate controlled
   test justifies a change.

For context, the fork's
[SM-S938U Boot 7 report](https://github.com/emiliauh/OneiOS/commit/00dee3deaa331edd9390035f3ffe7cff4c80e6a5)
recorded 8.4 ms median frame intervals during active native-resolution
scrolling. That is a comparison target, not a measured result for this PR.

## Other candidates for a separate change

| Candidate | What is new on the fork | What still needs proof |
|---|---|---|
| [DRM probe output](https://github.com/emiliauh/OneiOS/commit/a8bce218a70ea87ed0096e62a2c7e705b0f30c3b) | Named property values and bounded text summaries can make S24/S25/S26 mode, plane and format comparisons easier. | Unit-test malformed/binary property data; keep probing read-only. Diagnostic, not an FPS change. |
| [A830 audio playback prefill](https://github.com/emiliauh/OneiOS/commit/fa97c5b764a2542d7a90be0e709e0274acb3e959) | Extends silence prefill to the guest's actual playback start, not just the latency probe already present on main. | A/B first playback and route switches on S25 Ultra, preserving underrun and latency accounting. |
| [Motion and brightness](https://github.com/emiliauh/OneiOS/commit/8ccbca2470fb9780dff68e26fdfc31cce74f10a3) | Motion sampling based on guest demand, panel-scaled auto-brightness, and broader Android sensor HAL discovery. | Confirm autorotation and motion-client transitions, idle CPU, slider behavior and safe restoration; Android service inventory is not a guest test. |
| [Host-side GNSS](https://github.com/emiliauh/OneiOS/blob/f1508a665fcb279fe7c9f3b97e514711423453cd/docs/sensors-gnss.md) | Android HAL discovery and an implementation for reading fixes. | Keep access checks and start/stop lifecycle intact. Prove a real guest consumer receives fixes, not just that the Android service exists. |
| [Adreno WebGPU capability reporting](https://github.com/emiliauh/OneiOS/commit/59110b1f3811068d7dda1d9f68882fde3894a523) | Report features actually enabled by the translator instead of features merely described by the adapter. | Requires the underlying renderer support and a real Safari test; don't just advertise a capability. |

## Rollback

On SM-S938 models these runtime improvements take effect after updating.
For an A/B control or rollback on the same Data store, set
`gpu-frame-offload=0` (legacy presentation locking) and
`task-trim-pacing=0` (legacy trimming and idle clamp behavior) in the
existing `config/xnuhost.conf`, then restart the guest. Revert the candidate
guest plug-in separately if the artifact under test contains Turnip changes.
