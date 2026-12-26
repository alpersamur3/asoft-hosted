# GPU and CPU frame handoff

This work applies ideas from [iDroid](https://github.com/tiann/iDroid) to OneiOS's existing XNU and
DRM path. It does not use iDroid's kernel substitute, change rendering resolution, alter clock or
thermal policy, or replace the GPU backend. The optional blur experiment requires rebuilding the Metal RT plug-in.

## Takeover: skip redundant CPU work

- Notify the copy worker when the mailbox gains work, not on every replacement of a job already
  waiting. Notification remains immediate on the first post; no wait is introduced to batch frames.
- Keep small disjoint damage separate as pending frames are replaced or scanout buffers become
  stale. Copy each retained region before one flip. If damage exceeds the bounded region set, use its
  bounding rectangle. The asynchronous DRM copy path takes its damage from 64x64 tile hashes of the
  guest's scanout against the frame on the panel, not from the guest's flush rectangle: an unchanged
  frame is neither copied nor flipped, and only changed tiles are copied. A sync (2D/Camera) frame and
  a fallback to `DIRTYFB` invalidate that baseline so the next frame is copied whole. The `DIRTYFB`
  path copies the disjoint rectangles; only the synchronous `scanout_write`/`flush` writers keep one
  bounding region.
- Virtio-GPU publishes fences that retired together under one device-lock acquisition and signals
  the used queue once after returning the batch. Single completions are not delayed; the existing
  queue-reset generation check still runs under the device lock.

## Hosted: wait on the release fences

When all AHardwareBuffers are busy, the display helper waits for a release fence or completion
notification rather than waking on a 4 ms timer to recheck. This requires no GPU backend swap and
does not affect DRM Takeover.

## Metal RT: render-pass blur experiment

On a rebuilt guest bundle, `boot-args-add=oneios-blur-render-pass=1` asks QuartzCore in backboardd
to use its alternate blur implementation. The default stays unchanged until native-phone visual
and performance validation. An explicit process environment setting still wins; the log distinguishes
a live QuartzCore option from an environment-only request. Check App Library edge flings, widgets,
and translucent overlays against stock for visual parity. [iDroid's reference](https://github.com/tiann/iDroid/blob/main/scripts/boot-gpu.sh#L33-L47)
reports about 4.5 ms for an emulated compute pass on its hardware, not a OneiOS saving.

## What to measure

Compare stock and candidate at native 1440x3120 and 120 Hz on the same S24 Ultra, at the same
brightness, guest/runtime settings, power source and starting case temperature. Exercise repeated
launches/returns, scrolling, partial redraws, and settled idle. Use confirmed KMS flips and retain
long gaps. Compare p95 frame intervals, copied bytes, copy duration, CPU time, GPU busy time and the
same case and SoC sensor IDs. Test fast handback and repeat with the camera/display path in use.

| Change | Expected impact before hardware testing |
| --- | --- |
| Coalesced mailbox wakes | At most one notification per nonempty interval rather than one per post. Only replaced pending frames benefit. |
| Disjoint damage | In an illustrative diagonal pair of 64x64 updates, paint 8,192 pixels instead of a 4,492,800-pixel bounding box. This is a work bound, not a workload forecast. No pixel saving for full-screen damage. |
| Tile-hash damage (`display=drm`) | Skips a frame that changes no tile (no copy, no KMS commit) and copies only changed 64x64 tiles for a local change. Hashing costs one pass over the scanout (about 0.4 ms at 720x1560 and 1.5 ms at 1440x3120 on an M4, release, one core). The hash is not cryptographic; a sync frame or a `DIRTYFB` fallback costs one whole-frame copy. |
| Completion batching | For N chains that retire together: one used-queue notification attempt instead of N; the existing level-triggered IRQ could already suppress repeated electrical assertions. No change in GPU execution throughput. |
| Hosted AHB fences | Removes the 0–4 ms polling delay when an existing release fence becomes ready between retries, not the time needed for the compositor to release it. |
| Render-pass blur (opt-in) | May reduce GPU time for blur-heavy frames; no expected change for work without those effects. |
| Thermals | Less CPU work where the paths above are busy, but no verified degrees or sustained FPS estimate. |

GPU-written scanout is a separate prototype. Require compatible DRM formats/modifiers and real
release fences or confirmed page flips; a guessed retirement timeout must not release a GPU-owned
buffer. Keep the CPU-copy path when import or fencing cannot be proven. iDroid's host driver and
buffer APIs are not drop-in replacements for the OneiOS takeover stack.
