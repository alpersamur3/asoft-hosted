# Audio: speaker and microphone

No source here. The kernel side is UniXNU-droidvm's (f9121cd): `package/DroidVMAudio.cpp` (two `IOAudio2Device`s,
"Speaker" and "Mic") over `DroidVMVirtioSnd.c` (virtio-snd: 48 kHz S16, stereo out, mono in, 240-frame periods).
They are built into the hosted kernel by its audio archive, `oneios-tool kernel gen audio`
(since 2026-11-12; before, they were not built at all and iOS had no audio device): the transport unchanged,
`DroidVMAudio.cpp` staged with boot arguments for its UIDs and its output latency, and `OneiOSAudio.c`, the start
that `oneios_drivers_start` calls.

The device it drives is `runtime/bridges/devices/virtio_snd.c` at `/arm-io/virtio-snd` (`droidvm,virtio-snd`),
backed by the AAudio helper `oneios-audio`. Everything else (boot arguments, log lines, measurements):
`docs/hardware.md` section 6.

Since 2026-11-12 (media) the archive also stages a third device, UID "Actuator" (Core Haptics, UI and keyboard
taps): mono, the speaker's engine, its periods to `../haptics/oneios_haptic.c` (`oneios_haptic_actuator_play`), not to
virtio-snd. `docs/hardware.md` section 5.

Since 2026-11-14 the staged `DroidVMAudio.cpp` also gives the Speaker a volume control (a "controls" entry of -58..0 dB
and selector 2, which scales each output period; `asoft-audio-volume-db=N`, 0 = none), a larger "output safety offset"
(`asoft-audio-safety=FRAMES`, default 1440 = 30 ms) and counters for late data (short gaps of silent periods, the HAL's
write end); `OneiOSAudio.c` reports them and the AAudio helper logs the peak level it plays. Built and host tested, not
run on the phone. `docs/hardware.md` section 6, "Volume control, safety offset and late-data counters".

Since 2026-11-16 the volume is carried by the host when it can be: the phone's speaker path levels the samples it is
given, so a gain on them was not heard. xnuhost's virtio-snd has a word behind its configuration that says so; the
staged `DroidVMVirtioSnd.c` (`staged/audio_transport.rs`) reads and writes it, selector 2 sends the raw value there and
the periods go at full scale; the AAudio helper puts it on One UI's media volume index for the speaker
(`asoft-audio-host-volume=0`: the gain on the samples, as before). The Mic has a data-source control (a
multi-selector of 'imic', 'smic', 'fmic'; selectors 8 and 2; `asoft-audio-in-sources=0`: none): VirtualAudio builds
its microphone ports from it and refused the input route without it. The Speaker's engine counts its stalls (periods
taken late: above 20, 50, 100 ms, the longest) and how far ahead the HAL had written. Built and host tested, not run
on the phone. `docs/hardware.md` section 6, "The timebase, the volume on the host, the Mic's data sources, the engine's
timing".
