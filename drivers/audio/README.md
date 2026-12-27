# Audio: speaker and microphone

No source here. The kernel side is UniXNU-droidvm's (f9121cd): `package/DroidVMAudio.cpp` (two `IOAudio2Device`s,
"Speaker" and "Mic") over `DroidVMVirtioSnd.c` (virtio-snd: 48 kHz S16, stereo out, mono in, 240-frame periods).
They are built into the hosted kernel by its audio archive, `oneios-tool kernel gen audio`
(since 2026-11-12; before, they were not built at all and iOS had no audio device): the transport unchanged,
`DroidVMAudio.cpp` staged with boot arguments for its UIDs and its output latency, and `OneiOSAudio.c`, the start
that `oneios_drivers_start` calls.

The device it drives is `runtime/bridges/devices/virtio_snd.rs` at `/arm-io/virtio-snd` (`droidvm,virtio-snd`),
backed by the AAudio helper `oneios-audio`. Everything else (boot arguments, log lines, measurements):
`docs/hardware.md` section 6.

Since 2026-11-12 (media) the archive also stages a third device, UID "Actuator" (Core Haptics, UI and keyboard
taps): mono, the speaker's engine, its periods to `../haptics/oneios_haptic.c` (`oneios_haptic_actuator_play`), not to
virtio-snd. `docs/hardware.md` section 5.

Since 2026-11-13 (fix-haptics) the Actuator's user clients also report to `drivers/haptics`
(`oneios_haptic_actuator_event`, kinds `OH_EV_*` of `drivers/bridge/oneios_bridge.h`): an open and a close, each
selector, a refused selector (also a `SetStreamCurrentFormat` of the wrong size), the format asked (channels and rate),
each mapping. Log: `ONEIOS HAPTIC: Actuator: user client N opened by ...` and the `ONEIOS HAPTIC: counters:` line.
The Speaker and Mic are not changed.

Since 2026-11-15 (fix-audio-latency) the staged source also changes the speaker's latency and the ring's wrap
(`tools/oneios-tool/crates/oneios-kernel/src/staged/audio.rs`, the block after the Actuator's):
- the speaker's ring is `oneios-audio-ring=FRAMES` (default 1920 frames): CoreAudio's HAL caps a client's I/O buffer
  at 0.375 of a device's `io buffer frame size`, and the 8192-frame ring let iOS take 3072 frames (64 ms) for
  system sounds; now at most 720 (15 ms);
- the speaker hands each period on as it starts (its output safety offset is the period, 240 frames, not 480), so
  its device clock is the handoff and its output latency is the host's: `oneios-audio-latency`, which xnuhost now
  sets from the helper's measured latency (default 720 frames without it);
- every device: a period that runs over the ring's end goes through a bounce buffer (8192 is not a whole number of
  240-frame periods: the engine read and zeroed, and the microphone wrote, 208 frames past the ring's buffer once a
  ring, and never played its first 208 frames), and the zero time stamp moves at each wrap (before: every 245760
  frames, when a period happened to end on one);
- the speaker engine's timing for `OneiOSAudio.c`'s report: `ONEIOS AUDIO: speaker engine: N periods, taken late by
  N us on average (max N); the HAL wrote N..N frames ahead (N on average, N ms: iOS's I/O buffer and safety offset),
  N periods tight (ring N frames)`, and at attach `DroidVMAudio: speaker: ring N frames (iOS's I/O buffer at most N),
  safety offset 240, each period handed on as it starts; output latency N frames`.
The Mic keeps its 8192-frame ring and 480-frame safety offset; the Actuator its ring and timing (only the wrap fix
reaches it). `docs/hardware.md` section 6, "Latency end to end".

Since 2026-11-22 (fix-audio-volume-haptics) the Speaker has a hardware volume control (the staged source's block
"fix-audio-volume"): iOS 27's speaker route has the software volume mode HardwareOnly, and without a control audiomxd
threw at every volume set ("Volume Mode is HardwareOnly but physical device does not support HW volume"), so the keys,
the slider and the HUD did nothing. `controls` holds one volume (`vlme`, base class `levl`, output scope, element 0,
steps 0..128 over -64..0 dB in 0.5 dB steps, step 0 silence), the HAL's SetControlValue (selector 2) sets it, and the
speaker engine scales each period by its gain before virtio-snd; the host's helper plays at full scale
(`runtime/bridges/audio`). Log: `DroidVMAudio: speaker volume N of 128 (-X.Y dB, gain N of 65536), change N: ...`.
The Mic and the Actuator have no control. `docs/hardware.md` section 6, "Volume".

Since 2026-11-24 (fix-audio-late) the staged source (block "fix-audio-late") makes each engine thread (speaker, mic,
Actuator) a time-constraint thread of the guest's scheduler at its start (period and constraint 5 ms, computation
2.5 ms) and has it wait for its period with `TIMEOUT_URGENCY_SYS_CRITICAL` (no timer slop): boot-arg
`oneios-audio-rt`, default 1; 0 is the kernel priority (81) and `clock_delay_until` of before. The counter line's
`late` no longer counts the Actuator's periods (`oneios_actuator_late` apart), and `OneiOSAudio.c` prints `ONEIOS
AUDIO: late periods: speaker N over 1 ms, N over 5 ms, N over 20 ms of N, N written by the HAL only in part; Actuator
N over 5 ms; engine threads realtime N, refused N (oneios-audio-rt=1)`. No host thread is realtime. Cause, figures
and the phone lines to look for: `docs/hardware.md` section 6, "Late periods".

Since 2026-11-25 (fix-audio-curve) the speaker's volume follows UniXNU-sheng's curve (c8f92b2 `hal/ShengAudioPlugIn.c`,
BSD-2-Clause-Patent; block "fix-audio-curve"): boot-arg `oneios-audio-curve`, default 1. The control keeps its 128
even steps (iOS spreads its volume evenly over them) and reports -36..0 dB; the engine applies -36 x (1 - step/128)^2
dB to the step (a third of iOS's volume about -16 dB, half -9 dB, step 0 silent) instead of the linear -64..0 dB (half
-32 dB: the quietness of 2026-11-24). `oneios-audio-curve=0` is the linear curve of before. The change line names the
curve and gives the dB in tenths, and `OneiOSAudio.c`'s report says where the volume settled after a change: `ONEIOS
AUDIO: speaker volume N of 128 (-X.Y dB applied, gain N of 65536) after N changes (N since the last report); curve
...`. `docs/hardware.md` section 6, "The volume curve".

Since 2026-12-06 (fix-audio-crackle) the staged source (`tools/oneios-tool/crates/oneios-kernel/src/staged/audio.rs`,
block "fix-audio-crackle") fixes Safari YouTube Music crackling from S24 Ultra Boot 13:
- `oneios-audio-ring` now defaults to `12000` frames (`50 x 240` periods = 250 ms; clamped `960..16384`, was `1920`
  clamped to `8192`): CoreAudio caps a client's I/O buffer at `min(ring * 0.375, 4096)`, so `12000` allows Safari /
  WebKit's 4096-frame (85.33 ms) request (`VirtualAudio_Device.cpp:4453` previously threw
  `kAudioHardwareIllegalOperationError` and left Speaker stuck at 256 frames / 5.33 ms), while low-latency clients
  (SpringBoard clicks at 256, Music at 1024, games) keep the smaller I/O buffers they request;
- `oneios-audio-safety` (default `480` frames = 10 ms, clamped `240..4096`, was fixed `240` frames / 5 ms) gives
  `audiomxd` 10 ms of safety offset against hosted wakeup jitter (eliminating partial/zeroed HAL writes);
- `oneiosPublishZeroStamp` publishes `{sampleTime, hostTime}` in `EngineStatus` with a single 16-byte ARM64 `stp`
  for Speaker, Mic, and Actuator, preventing torn `(old sampleTime, new hostTime)` reads across vCPU preemptions that
  triggered `HALS_IORawClock::Update: Re-anchoring IO timeline` (`TimeStampOutOfLine`). `docs/hardware.md` section 6,
  "Safari YouTube Music crackling".

Since 2026-12-06 (fix-mic-capture, host-tested, needs Boot 15 phone boot) the staged source
(`tools/oneios-tool/crates/oneios-kernel/src/staged/audio.rs`, block "fix-mic-capture") and host audio bridge
(`runtime/bridges/audio/aaudio_helper.rs`, `oneios_audio.rs`, `backend.rs`, `runtime/bridges/devices/virtio_snd.rs`)
fix end-to-end microphone capture:
- **Flat `Mic` controls array:** `oneiosMicAllControls()` previously passed the `OSArray*` from `oneiosMicVolumeControl()`
  directly to `list->setObject(v)`, nesting `[dsrc_dict, [vlme_dict]]` inside `controls`. CoreAudio ignored the nested
  array, logged `VolumeControl.cpp:79 Device Mic does not support hardware volume range property [inpt/0]`, and omitted
  `Mic` from `VirtualAudio_Devices` in Boot 13 (`VirtualAudio_Devices (2)` = Speaker + Actuator only). Flattening the
  entries registers both `dsrc` and `vlme` directly on `Mic`.
- **`Mic` ring and safety offset:** `oneios_mic_ring` defaults to `12000` frames (`50 x 240`, boot-arg
  `oneios-audio-mic-ring=` `960..16384`; CoreAudio caps client buffers at `0.375 * ring`, allowing up to 4096 frames),
  and `oneios_mic_safety` defaults to `480` frames (10 ms, boot-arg `oneios-audio-mic-safety=` `240..4096`).
- **Host AAudio mic fallbacks, framing, and reconnect:** `oneios-audio` falls back across input presets
  (`VOICE_RECOGNITION` -> `GENERIC` -> `UNPROCESSED` -> `CAMCORDER`) and stereo-to-mono downmix if mono capture is
  rejected; accumulates short AAudio reads into exact 240-frame `AU_PCM` packets (and `virtio_snd.rs` accumulates
  partial reads without zero-padding gaps and exits cleanly on `EPIPE`); reconnects on `AAUDIO_ERROR_DISCONNECTED`;
  and calls `request_stop()` before joining `in_thread` so stopping the mic does not stall Speaker for 200 ms.
  `docs/hardware.md` section 6, "End-to-end microphone capture".

Since 2026-12-06 (fix-mic-open-thread; host-tested, not booted), the host bridge no longer loses a recording to a slow
AAudio input open. In S24 Ultra Boot 15b the open took about 5 s on `oneios-audio`'s only loop. The speaker's socket
filled, xnuhost's `AU_STOP` of the microphone was dropped (`MSG_DONTWAIT`), and the microphone ran on for 4500 s while
Voice Memos saved silence. Now the microphone is opened on its own `audio-reader` thread and a STOP during the open closes
the stream when the open returns (`aaudio_helper.rs`). START, STOP and PROBE wait up to 50 ms for room in the socket and
are logged if still lost (`backend.rs`). Each recording ends with one `virtio-snd: microphone capture ended (...)` line
giving the periods delivered to the guest (`virtio_snd.rs`). `docs/hardware.md` section 6, "The microphone's open off the
helper's main loop".
