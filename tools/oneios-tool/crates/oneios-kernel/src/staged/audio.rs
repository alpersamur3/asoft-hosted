// From build-oneios-audio.py (stage_audio), written out by a helper of the port and kept by hand since.
// Credits: the block "fix-audio-curve" takes the speaker's volume curve (-36 x (1 - s)^2 dB, `kMinDb`, `toDb`) from
// UniXNU/UniXNU-sheng c8f92b2 `hal/ShengAudioPlugIn.c` (BSD-2-Clause-Patent, iPadOS 27.0.1 24A446), into the staged
// DroidVMAudio.cpp (UniXNU-droidvm's, BSD-2-Clause-Patent). CREDITS.md, docs/references.md.
/// DroidVMAudio.cpp's lines that change.
pub const AUDIO: &[(&str, &str)] = &[
    ("extern kmod_info_t g_kernel_kmod_info;\n",
     concat!("extern kmod_info_t g_kernel_kmod_info;\n",
             "// OneiOS (build-oneios-audio.py): the UIDs and the speaker's output latency, from boot arguments at attach.\n",
             "#include <pexpert/pexpert.h>\n",
             "static uint32_t oneios_output_latency = ", output_latency!(), ";\n",
             "static char oneios_out_uid[32] = \"Speaker\", oneios_in_uid[32] = \"Mic\";\n",
             "// OneiOS: the \"Actuator\" device (haptics): drivers/haptics/oneios_haptic.c takes its periods.\n",
             "extern \"C\" bool oneios_haptic_actuator_ready(void);\n",
             "extern \"C\" void oneios_haptic_actuator_published(bool yes);\n",
             "extern \"C\" void oneios_haptic_actuator_running(bool on);\n",
             "extern \"C\" uint32_t oneios_haptic_actuator_play(const int16_t *frames, uint32_t count, uint32_t channels);\n",
             "// OneiOS: what the Actuator's user clients do (the kinds are drivers/bridge/oneios_bridge.h's OH_EV_*).\n",
             "extern \"C\" void oneios_haptic_actuator_event(uint32_t kind, uint32_t a, uint32_t b);\n",
             "static uint32_t oneios_actuator_on = 1, oneios_actuator_channels = 1;\n",
             "static bool oneios_publishing_actuator;\n",
             "extern \"C\" { volatile uint64_t oneios_actuator_frames; }\n")),
    ("    bool isInput;\n",
     concat!("    bool isInput;\n",
             "    bool isActuator = false;   // OneiOS: the \"Actuator\" output: its periods go to drivers/haptics\n")),
    ("    uint32_t channels() const { return isInput ? InputChannels : OutputChannels; }\n",
     "    uint32_t channels() const { return isInput ? InputChannels : isActuator ? oneios_actuator_channels : OutputChannels; }\n"),
    ("        transportSet(!isInput, true);\n",
     "        if (isActuator) oneios_haptic_actuator_running(true); else transportSet(!isInput, true);\n"),
    ("        transportSet(!isInput, false);\n",
     "        if (isActuator) oneios_haptic_actuator_running(false); else transportSet(!isInput, false);\n"),
    ("            const uint32_t played = droidvm_snd_play(at, PeriodFrames);\n",
     "            const uint32_t played = isActuator ? oneios_haptic_actuator_play(at, PeriodFrames, ch) : droidvm_snd_play(at, PeriodFrames);\n"),
    ("            droidvm_audio_played = droidvm_audio_played + played;\n",
     concat!("            if (isActuator) oneios_actuator_frames = oneios_actuator_frames + played;\n",
             "            else droidvm_audio_played = droidvm_audio_played + played;\n")),
    ("        droidvm_audio_periods = droidvm_audio_periods + 1;\n",
     "        if (!isActuator) droidvm_audio_periods = droidvm_audio_periods + 1;\n"),
    ("    DroidVMAudioDevice *device = OSTypeAlloc(DroidVMAudioDevice);\n",
     concat!("    DroidVMAudioDevice *device = OSTypeAlloc(DroidVMAudioDevice);\n",
             "    if (device) device->isActuator = oneios_publishing_actuator;   // OneiOS: before initRole sizes the ring\n")),
    ("    setNumber(e, \"output latency\", Latency);\n",
     "    setNumber(e, \"output latency\", isActuator ? Latency : oneios_output_latency);   // OneiOS: the host path's latency\n"),
    (concat!("    bool speaker = publishDevice(resources, false, \"Speaker\", \"droidvm-audio-out\");\n",
             "    bool mic = publishDevice(resources, true, \"Mic\", \"droidvm-audio-in\");\n"),
     concat!("    // OneiOS: oneios-audio-out-uid, oneios-audio-in-uid (none: no microphone), oneios-audio-latency.\n",
             "    PE_parse_boot_arg_str(\"oneios-audio-out-uid\", oneios_out_uid, sizeof(oneios_out_uid));\n",
             "    PE_parse_boot_arg_str(\"oneios-audio-in-uid\", oneios_in_uid, sizeof(oneios_in_uid));\n",
             "    PE_parse_boot_argn(\"oneios-audio-latency\", &oneios_output_latency, sizeof(oneios_output_latency));\n",
             "    bool speaker = publishDevice(resources, false, oneios_out_uid, \"droidvm-audio-out\");\n",
             "    bool mic = strcmp(oneios_in_uid, \"none\") != 0 && publishDevice(resources, true, oneios_in_uid, \"droidvm-audio-in\");\n",
             "    // OneiOS: the Actuator (haptics), when drivers/haptics has the host's actuator; oneios-actuator=0 leaves it out.\n",
             "    PE_parse_boot_argn(\"oneios-actuator\", &oneios_actuator_on, sizeof(oneios_actuator_on));\n",
             "    PE_parse_boot_argn(\"oneios-actuator-channels\", &oneios_actuator_channels, sizeof(oneios_actuator_channels));\n",
             "    if (oneios_actuator_channels != 2) oneios_actuator_channels = 1;\n",
             "    oneios_publishing_actuator = true;\n",
             "    bool actuator = oneios_actuator_on && oneios_haptic_actuator_ready() && publishDevice(resources, false, \"Actuator\", \"oneios-actuator\");\n",
             "    oneios_publishing_actuator = false;\n",
             "    oneios_haptic_actuator_published(actuator);\n")),
    ("    IOLog(\"DroidVMAudio: published Speaker=%d Mic=%d as IOAudio2Devices\\n\", speaker, mic);\n",
     concat!("    IOLog(\"DroidVMAudio: published Speaker=%d Mic=%d Actuator=%d as IOAudio2Devices (UIDs %s, %s, Actuator x%u; output latency %u frames)\\n\", speaker, mic,\n",
             "          actuator, oneios_out_uid, oneios_in_uid, oneios_actuator_channels, oneios_output_latency);\n")),
    // fix-haptics (2026-11-13): the Actuator's user clients, for drivers/haptics' log lines and counter line: who opens
    // it, which selectors it gets and refuses, which format the HAL asks for, which memory it maps (OH_EV_* 0..5).
    ("    droidvm_audio_clients = droidvm_audio_clients + 1;\n",
     concat!("    droidvm_audio_clients = droidvm_audio_clients + 1;\n",
             "    if (device->isActuator) oneios_haptic_actuator_event(0, 0, 0);   // OneiOS: opened\n")),
    ("    droidvm_audio_clients = droidvm_audio_clients - 1;\n",
     concat!("    droidvm_audio_clients = droidvm_audio_clients - 1;\n",
             "    if (device && device->isActuator) oneios_haptic_actuator_event(1, 0, 0);   // OneiOS: closed\n")),
    ("    droidvm_audio_selectors = droidvm_audio_selectors + 1;\n",
     concat!("    droidvm_audio_selectors = droidvm_audio_selectors + 1;\n",
             "    if (device && device->isActuator) oneios_haptic_actuator_event(2, selector, 0);   // OneiOS: a selector\n")),
    ("        droidvm_audio_bad_selectors = droidvm_audio_bad_selectors + 1;\n",
     concat!("        droidvm_audio_bad_selectors = droidvm_audio_bad_selectors + 1;\n",
             "        if (device && device->isActuator) oneios_haptic_actuator_event(3, selector, 0);   // OneiOS: refused\n")),
    ("        if (a->scalarInputCount < 1 || a->structureInputSize != sizeof f) return kIOReturnBadArgument;\n",
     concat!("        if (a->scalarInputCount < 1 || a->structureInputSize != sizeof f) {\n",
             "            if (device->isActuator) oneios_haptic_actuator_event(3, selector, 0);   // OneiOS: refused (its size)\n",
             "            return kIOReturnBadArgument;\n",
             "        }\n")),
    ("        memcpy(&f, a->structureInput, sizeof f);\n",
     concat!("        memcpy(&f, a->structureInput, sizeof f);\n",
             "        if (device->isActuator)   // OneiOS: the format the HAL asks of the Actuator\n",
             "            oneios_haptic_actuator_event(4, f.channels | device->channels() << 16, uint32_t(f.rate >> 32));\n")),
    ("    droidvm_audio_maps = droidvm_audio_maps + 1;\n",
     concat!("    droidvm_audio_maps = droidvm_audio_maps + 1;\n",
             "    if (device->isActuator) oneios_haptic_actuator_event(5, type, 0);   // OneiOS: a mapping\n")),
    // fix-audio-latency (2026-11-15): the speaker's latency inside the guest, and the ring's wrap (every device).
    //  - iOS's I/O buffer: the HAL caps it at 0.375 of the device's "io buffer frame size" (CoreAudio's
    //    HALS_IOContextDescription::CalculateMaximumIOBufferFrameSize: the smallest ring of the context x 0.375, at
    //    most 4096), and system sounds take the cap: 3072 frames (64 ms) of the 8192-frame ring. The speaker's ring is
    //    oneios-audio-ring=FRAMES (default 1920, 8 periods: at most 720 frames, 15 ms).
    //  - The speaker hands a period on as it starts (the HAL has written it by then: its safety offset is that
    //    period, 240 frames, not 480), so the device clock is the handoff and the output latency is the host's alone.
    //  - A period that runs over the ring's end goes through a bounce buffer in two parts. 8192 is not a whole
    //    number of 240-frame periods: the period at 8160 read and zeroed (the microphone's wrote) 208 frames past the
    //    ring's buffer, and the ring's first 208 frames were never played. The zero time stamp moves at each wrap
    //    (the multiple of the ring the last period crossed), not only when a period ends on one (every 245760 frames).
    //  - The speaker engine's timing for OneiOSAudio.c's report: how late it took each period, how far ahead the HAL
    //    has written (EngineStatus +0x20), how often that came within a period of the ring's end.
    ("uint32_t droidvm_snd_capture(int16_t *frames, uint32_t count);\n",
     concat!("uint32_t droidvm_snd_capture(int16_t *frames, uint32_t count);\n",
             "// OneiOS (fix-audio-latency): the speaker's ring (oneios-audio-ring) and its engine's timing (OneiOSAudio.c reports it).\n",
             "uint32_t oneios_speaker_ring = 1920;\n",
             "volatile uint64_t oneios_speaker_periods, oneios_speaker_late_sum, oneios_speaker_late_max, oneios_speaker_leads,\n",
             "    oneios_speaker_lead_sum, oneios_speaker_lead_min = ~0ULL, oneios_speaker_lead_max, oneios_speaker_lead_last, oneios_speaker_tight;\n")),
    ("    uint32_t seed;\n",
     concat!("    uint32_t seed;\n",
             "    uint32_t ringFrames = RingFrames;   // OneiOS: the speaker's is oneios_speaker_ring\n",
             "    bool speakerEngine() const { return !isInput && !isActuator; }   // OneiOS: hands a period on as it starts\n",
             "    void oneiosSpeakerPeriod(uint64_t deadline, uint64_t done);\n")),
    ("    ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, Shared, RingFrames * 2 * channels(), page_size);\n",
     concat!("    ringFrames = speakerEngine() ? oneios_speaker_ring : RingFrames;   // OneiOS\n",
             "    ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, Shared, ringFrames * 2 * channels(), page_size);\n")),
    ("    setNumber(e, \"output safety offset\", SafetyOffset);\n",
     "    setNumber(e, \"output safety offset\", speakerEngine() ? PeriodFrames : SafetyOffset);   // OneiOS: written by the period's start\n"),
    ("    setNumber(e, \"io buffer frame size\", RingFrames);\n",
     "    setNumber(e, \"io buffer frame size\", ringFrames);   // OneiOS: iOS's I/O buffer is at most 0.375 of it\n"),
    ("void DroidVMAudioDevice::engineMain(void *self, wait_result_t) { static_cast<DroidVMAudioDevice *>(self)->run(); }\n",
     concat!("void DroidVMAudioDevice::engineMain(void *self, wait_result_t) { static_cast<DroidVMAudioDevice *>(self)->run(); }\n",
             "\n",
             "// OneiOS (fix-audio-latency): the speaker at the start of its period `done` (the deadline has passed): the zero time\n",
             "// stamp of a wrap the last period crossed (in the past now, as a DMA wrap's), and the timing counters: how late the\n",
             "// period was taken (us), how far ahead of it the HAL has written (its write end: iOS's I/O buffer and safety offset as\n",
             "// used), and whether that came within a period of overwriting what is not yet taken (the ring too small for them).\n",
             "void DroidVMAudioDevice::oneiosSpeakerPeriod(uint64_t deadline, uint64_t done) {\n",
             "    EngineStatus *s = status();\n",
             "    const uint64_t wrap = done / ringFrames * ringFrames;\n",
             "    if (done && wrap + PeriodFrames > done) {\n",
             "        s->hostTime = startTime + absolute(wrap);\n",
             "        __asm__ volatile(\"dmb ish\" ::: \"memory\");\n",
             "        s->sampleTime = wrap;\n",
             "        __asm__ volatile(\"dmb ish\" ::: \"memory\");\n",
             "    }\n",
             "    const uint64_t now = mach_absolute_time();\n",
             "    uint64_t late = 0;\n",
             "    if (now > deadline) absolutetime_to_nanoseconds(now - deadline, &late);\n",
             "    late /= 1000;\n",
             "    oneios_speaker_periods = oneios_speaker_periods + 1;\n",
             "    oneios_speaker_late_sum = oneios_speaker_late_sum + late;\n",
             "    if (late > oneios_speaker_late_max) oneios_speaker_late_max = late;\n",
             "    const uint64_t written = s->writeEnd;\n",
             "    oneios_speaker_lead_last = written;\n",
             "    if (written <= done) return;\n",
             "    const uint64_t lead = written - done;\n",
             "    oneios_speaker_leads = oneios_speaker_leads + 1;\n",
             "    oneios_speaker_lead_sum = oneios_speaker_lead_sum + lead;\n",
             "    if (lead < oneios_speaker_lead_min) oneios_speaker_lead_min = lead;\n",
             "    if (lead > oneios_speaker_lead_max) oneios_speaker_lead_max = lead;\n",
             "    if (lead + PeriodFrames > ringFrames) oneios_speaker_tight = oneios_speaker_tight + 1;\n",
             "}\n")),
    ("        const uint64_t deadline = startTime + absolute(done + PeriodFrames);\n",
     concat!("        // OneiOS: the speaker takes a period as it starts (the HAL has written it a safety offset of one period\n",
             "        // ahead), the others once it has passed.\n",
             "        const bool early = speakerEngine();\n",
             "        const uint64_t deadline = startTime + absolute(done + (early ? 0 : PeriodFrames));\n")),
    ("        int16_t *at = buffer + uint32_t(done % RingFrames) * ch;\n",
     concat!("        if (early) oneiosSpeakerPeriod(deadline, done);\n",
             "        // OneiOS: a period over the ring's end goes through `wrapped`, in two parts.\n",
             "        int16_t wrapped[PeriodFrames * 2];\n",
             "        const uint32_t first = uint32_t(done % ringFrames), part = ringFrames - first < PeriodFrames ? ringFrames - first : PeriodFrames;\n",
             "        int16_t *at = part == PeriodFrames ? buffer + first * ch : wrapped;\n",
             "        if (at == wrapped && !isInput) {\n",
             "            memcpy(wrapped, buffer + first * ch, part * 2 * ch);\n",
             "            memcpy(wrapped + part * ch, buffer, (PeriodFrames - part) * 2 * ch);\n",
             "        }\n")),
    ("        done += PeriodFrames;\n",
     concat!("        if (at == wrapped) {   // OneiOS: back into the ring (the microphone's frames; the speaker's silence)\n",
             "            memcpy(buffer + first * ch, wrapped, part * 2 * ch);\n",
             "            memcpy(buffer, wrapped + part * ch, (PeriodFrames - part) * 2 * ch);\n",
             "        }\n",
             "        done += PeriodFrames;\n")),
    ("        if (done % RingFrames == 0) {\n",
     concat!("        // OneiOS: at the wrap the period crossed (the speaker's is set as its next period starts).\n",
             "        const uint64_t wrap = done / ringFrames * ringFrames;\n",
             "        if (!early && wrap + PeriodFrames > done) {\n")),
    ("            s->hostTime = startTime + absolute(done);\n",
     "            s->hostTime = startTime + absolute(wrap);\n"),
    ("            s->sampleTime = done;\n",
     "            s->sampleTime = wrap;\n"),
    ("    droidvm_audio_stage = 3;\n",
     concat!("    // OneiOS: oneios-audio-ring=FRAMES, the speaker's ring (960..8192; best a whole number of 240-frame periods).\n",
             "    PE_parse_boot_argn(\"oneios-audio-ring\", &oneios_speaker_ring, sizeof(oneios_speaker_ring));\n",
             "    if (oneios_speaker_ring < 4 * PeriodFrames) oneios_speaker_ring = 4 * PeriodFrames;\n",
             "    if (oneios_speaker_ring > RingFrames) oneios_speaker_ring = RingFrames;\n",
             "    droidvm_audio_stage = 3;\n")),
    ("    droidvm_audio_stage = 4;\n",
     concat!("    droidvm_audio_stage = 4;\n",
             "    IOLog(\"DroidVMAudio: speaker: ring %u frames (iOS's I/O buffer at most %u), safety offset %u, each period handed on as it \"\n",
             "          \"starts; output latency %u frames\\n\", oneios_speaker_ring, oneios_speaker_ring * 3 / 8, (unsigned)PeriodFrames, oneios_output_latency);\n")),
    // fix-audio-volume (2026-11-22): the speaker's hardware volume. VirtualAudio's speaker route has the software volume
    // mode HardwareOnly, and a physical device without a volume control made audiomxd throw at every volume set
    // ("Volume Mode is HardwareOnly but physical device does not support HW volume", OutputVolumeControl_HAL_Common.cpp
    // :1423, 10-17 times a boot): no volume, no HUD, the keys and the slider changed nothing. The Speaker now publishes
    // a volume control in its "controls" (the HAL's IOAudio2 description, read in 24A446's CoreAudio:
    // HALS_IOA2Control::SynchronizeWithDictionary, HALS_IOA2UCDevice::SetControlValue), takes the HAL's SetControlValue
    // (selector 2: control ID and value in, the value taken out) and scales its periods by it before the transport,
    // so iOS's volume is the one that counts (the host's helper plays at full scale, runtime/bridges/audio).
    ("uint32_t oneios_speaker_ring = 1920;\n",
     concat!("uint32_t oneios_speaker_ring = 1920;\n",
             "// OneiOS (fix-audio-volume): the speaker's volume step (0..128, VirtualAudio's), its gain (Q16) and how often it changed.\n",
             "volatile uint32_t oneios_speaker_volume = 128, oneios_speaker_gain = 65536, oneios_speaker_volume_sets;\n")),
    ("uint64_t absolute(uint64_t frames) { uint64_t t; nanoseconds_to_absolutetime(frames * 1000000000ULL / Rate, &t); return t; }\n",
     concat!("uint64_t absolute(uint64_t frames) { uint64_t t; nanoseconds_to_absolutetime(frames * 1000000000ULL / Rate, &t); return t; }\n",
             "// OneiOS (fix-audio-volume): the speaker's volume control as the HAL reads it (24A446 CoreAudio's HALS_IOA2Control):\n",
             "// class 'vlme', base class 'levl', output scope, main element; integers 0..128 over one range from -64 dB in 0.5 dB\n",
             "// steps (dB values Fixed64, as the sample rates). Step 0 is silence, 128 is 0 dB (the stream as iOS made it).\n",
             "enum : uint32_t { OneiosVolumeID = 1, OneiosVolumeSteps = 128 };\n",
             "const uint32_t oneios_volume_gain[OneiosVolumeSteps + 1] = {   // Q16: 65536 x 10^((step / 2 - 64) / 20), 0 at step 0\n",
             "    0, 44, 46, 49, 52, 55, 58, 62, 66, 69, 74, 78, 83, 87, 93, 98,\n",
             "    104, 110, 117, 123, 131, 139, 147, 155, 165, 174, 185, 196, 207, 220, 233, 246,\n",
             "    261, 276, 293, 310, 328, 348, 369, 390, 414, 438, 464, 491, 521, 551, 584, 619,\n",
             "    655, 694, 735, 779, 825, 874, 926, 981, 1039, 1100, 1165, 1234, 1308, 1385, 1467, 1554,\n",
             "    1646, 1744, 1847, 1957, 2072, 2195, 2325, 2463, 2609, 2764, 2927, 3101, 3285, 3479, 3685, 3904,\n",
             "    4135, 4380, 4640, 4915, 5206, 5514, 5841, 6187, 6554, 6942, 7353, 7789, 8250, 8739, 9257, 9806,\n",
             "    10387, 11002, 11654, 12345, 13076, 13851, 14672, 15541, 16462, 17437, 18471, 19565, 20724, 21952, 23253, 24631,\n",
             "    26090, 27636, 29274, 31008, 32846, 34792, 36854, 39037, 41350, 43801, 46396, 49145, 52057, 55142, 58409, 61870,\n",
             "    65536,\n",
             "};\n",
             "OSArray *oneiosControls(bool volume) {\n",
             "    OSArray *list = OSArray::withCapacity(1);\n",
             "    if (!list || !volume) return list;\n",
             "    OSDictionary *c = OSDictionary::withCapacity(12), *range = OSDictionary::withCapacity(4);\n",
             "    OSArray *map = OSArray::withCapacity(1);\n",
             "    if (c && range && map) {\n",
             "        setNumber(c, \"control ID\", OneiosVolumeID);\n",
             "        setNumber(c, \"base class\", 0x6c65766c);   // 'levl'\n",
             "        setNumber(c, \"class\", 0x766c6d65);        // 'vlme'\n",
             "        setNumber(c, \"scope\", 0x6f757470);        // 'outp'\n",
             "        setNumber(c, \"element\", 0);\n",
             "        c->setObject(\"read only\", kOSBooleanFalse);\n",
             "        setNumber(c, \"value\", oneios_speaker_volume);\n",
             "        setNumber(c, \"minimum value\", 0);\n",
             "        setNumber(c, \"maximum value\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"start int value\", 0);\n",
             "        setNumber(range, \"start db value\", uint64_t(int64_t(-64) * (int64_t(1) << 32)), 64);\n",
             "        setNumber(range, \"integer steps\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"db per step\", uint64_t(1) << 31, 64);   // 0.5 dB\n",
             "        map->setObject(range);\n",
             "        c->setObject(\"range map\", map);\n",
             "        list->setObject(c);\n",
             "    }\n",
             "    OSSafeReleaseNULL(c); OSSafeReleaseNULL(range); OSSafeReleaseNULL(map);\n",
             "    return list;\n",
             "}\n",
             "// One period of the speaker at the volume's gain, in place (480 multiplies a 5 ms period; nothing at 0 dB).\n",
             "void oneiosVolume(int16_t *s, uint32_t n) {\n",
             "    const int32_t g = int32_t(oneios_speaker_gain);\n",
             "    if (g >= 65536) return;\n",
             "    for (uint32_t i = 0; i < n; i++) s[i] = int16_t((int32_t(s[i]) * g) >> 16);\n",
             "}\n")),
    ("            const uint32_t captured = droidvm_snd_capture(at, PeriodFrames);\n",
     concat!("            const uint32_t captured = droidvm_snd_capture(at, PeriodFrames);\n",
             "            oneiosMicGain(at, captured * ch);   // OneiOS (fix-mic-volume): iOS's input volume\n")),
    ("    if (OSArray *a = OSArray::withCapacity(1)) { e->setProperty(\"controls\", a); a->release(); }\n",
     "    if (OSArray *a = oneiosControls(speakerEngine())) { e->setProperty(\"controls\", a); a->release(); }   // OneiOS: the speaker's volume\n"),
    ("    void oneiosSpeakerPeriod(uint64_t deadline, uint64_t done);\n",
     concat!("    void oneiosSpeakerPeriod(uint64_t deadline, uint64_t done);\n",
             "    uint32_t oneiosSetVolume(uint64_t value, IORegistryEntry *client);   // OneiOS: the speaker's volume control\n")),
    ("    if (lead + PeriodFrames > ringFrames) oneios_speaker_tight = oneios_speaker_tight + 1;\n}\n",
     concat!("    if (lead + PeriodFrames > ringFrames) oneios_speaker_tight = oneios_speaker_tight + 1;\n}\n",
             "\n",
             "// OneiOS (fix-audio-volume): VirtualAudio's volume through the HAL's SetControlValue: the step (clamped to 0..128), its\n",
             "// gain for the engine, and the description again (on the device and the client: the HAL reads it through both). The\n",
             "// first 16 changes are logged, then every 64th.\n",
             "uint32_t DroidVMAudioDevice::oneiosSetVolume(uint64_t value, IORegistryEntry *client) {\n",
             "    const int32_t asked = int32_t(uint32_t(value));\n",
             "    const uint32_t v = asked < 0 ? 0 : asked > int32_t(OneiosVolumeSteps) ? OneiosVolumeSteps : uint32_t(asked);\n",
             "    const bool changed = v != oneios_speaker_volume;\n",
             "    oneios_speaker_gain = oneios_volume_gain[v];\n",
             "    oneios_speaker_volume = v;\n",
             "    if (OSArray *a = oneiosControls(true)) {\n",
             "        setProperty(\"controls\", a);\n",
             "        if (client) client->setProperty(\"controls\", a);\n",
             "        a->release();\n",
             "    }\n",
             "    if (changed) {\n",
             "        const uint32_t n = oneios_speaker_volume_sets + 1;   // no read of a volatile assignment (C++20)\n",
             "        oneios_speaker_volume_sets = n;\n",
             "        const uint32_t down = OneiosVolumeSteps - v;   // half dB below 0 dB\n",
             "        if (n <= 16 || n % 64 == 0)\n",
             "            IOLog(\"DroidVMAudio: speaker volume %u of %u (%s%u.%u dB, gain %u of 65536), change %u: iOS's volume, applied here \"\n",
             "                  \"(the host plays at full scale)\\n\", v, (unsigned)OneiosVolumeSteps, v == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n",
             "                  down / 2, down % 2 * 5, oneios_speaker_gain, n);\n",
             "    }\n",
             "    return v;\n",
             "}\n")),
    (concat!("    case 2:                                                // SetControlValue: no controls are published\n",
             "        return kIOReturnBadArgument;\n"),
     concat!("    case 2: {                                              // SetControlValue: the speaker's volume (OneiOS)\n",
             "        if (!device->speakerEngine() || a->scalarInputCount < 2 || a->scalarInput[0] != OneiosVolumeID) return kIOReturnBadArgument;\n",
             "        const uint32_t v = device->oneiosSetVolume(a->scalarInput[1], this);\n",
             "        if (a->scalarOutputCount >= 1) { a->scalarOutput[0] = v; a->scalarOutputCount = 1; }\n",
             "        return kIOReturnSuccess;\n",
             "    }\n")),
    ("            const uint32_t played = isActuator ? oneios_haptic_actuator_play(at, PeriodFrames, ch) : droidvm_snd_play(at, PeriodFrames);\n",
     concat!("            if (!isActuator) oneiosVolume(at, PeriodFrames * ch);   // OneiOS: iOS's volume (the speaker's control)\n",
             "            const uint32_t played = isActuator ? oneios_haptic_actuator_play(at, PeriodFrames, ch) : droidvm_snd_play(at, PeriodFrames);\n")),
    // fix-audio-late (2026-11-24): the engines' threads in the guest's realtime band, their wait with no timer slop, and
    // their lateness counted by device. The phone (2026-11-24 01:17, kernel e79886d9): the speaker engine took its
    // periods 1.4-1.6 ms late on average and up to 98 ms late (`speaker engine: 3618 periods, taken late by 1622 us on
    // average (max 98149)`, 412 periods tight), while VM_pageout_scan took 14.7 s of CPU in those 30 s and the two
    // VM_compressor threads 7.3 s in the 30 s before (0051's kernel_task line). The engine is a kernel thread at
    // BASEPRI_KERNEL (81): under the pageout and compressor threads (BASEPRI_VM, 91), daemon.deferred-dealloc and the
    // high thread calls (93), so on a guest at 800 % it waited for them; and clock_delay_until's wait (SYS_NORMAL
    // urgency) has the kernel tier's timer slop: an eighth of the wait, at most 1 ms, up to twice that with the user idle
    // level (timer_call_slop, arm_timer.c's tcoal_prio_params): about the measured average. oneios-audio-rt=1 (the
    // default): at its start each engine thread asks THREAD_TIME_CONSTRAINT_POLICY (period and constraint one period,
    // computation half of it: XNU's floor for that constraint), so it runs before every non-realtime thread and its
    // preemption IPIs are immediate; its wait is TIMEOUT_URGENCY_SYS_CRITICAL (no slop). oneios-audio-rt=0: kernel
    // priority and clock_delay_until, as before. And the late count: `droidvm_audio_late` counted the Actuator's periods
    // too, which `droidvm_audio_periods` does not (the session's "engine 0 periods, 77 late" were all the Actuator's);
    // now the Actuator's are oneios_actuator_late, and the speaker's lateness is counted by size (over 1, 5, 20 ms), with
    // the periods the HAL had written only in part when they were taken (its own lateness, not the engine's).
    ("uint32_t oneios_speaker_ring = 1920;\n",
     concat!("uint32_t oneios_speaker_ring = 1920;\n",
             "// OneiOS (fix-audio-late): oneios-audio-rt (the engines' threads realtime, their wait without slop) and the lateness counters.\n",
             "uint32_t oneios_audio_rt = 1;\n",
             "volatile uint32_t oneios_audio_rt_set, oneios_audio_rt_refused;\n",
             "volatile uint64_t oneios_speaker_late_1ms, oneios_speaker_late_5ms, oneios_speaker_late_20ms, oneios_speaker_short, oneios_actuator_late;\n")),
    ("#include <kern/thread.h>\n",
     concat!("#include <kern/thread.h>\n",
             "#include <mach/thread_policy.h>   // OneiOS (fix-audio-late): the engines' time constraint\n",
             "#include <mach/thread_act.h>\n")),
    ("    uint32_t oneiosSetVolume(uint64_t value, IORegistryEntry *client);   // OneiOS: the speaker's volume control\n",
     concat!("    uint32_t oneiosSetVolume(uint64_t value, IORegistryEntry *client);   // OneiOS: the speaker's volume control\n",
             "    bool oneiosRealtimeSaid = false;\n",
             "    void oneiosRealtime();                // OneiOS (fix-audio-late): the engine's thread realtime (oneios-audio-rt)\n",
             "    void oneiosWait(uint64_t deadline);   // OneiOS (fix-audio-late): to the period's deadline, no timer slop\n")),
    ("void DroidVMAudioDevice::engineMain(void *self, wait_result_t) { static_cast<DroidVMAudioDevice *>(self)->run(); }\n",
     concat!("void DroidVMAudioDevice::engineMain(void *self, wait_result_t) { static_cast<DroidVMAudioDevice *>(self)->run(); }\n",
             "\n",
             "// OneiOS (fix-audio-late): the engine's thread (the caller) as a time-constraint thread of one period: period and\n",
             "// constraint 5 ms, computation 2.5 ms (XNU raises a computation under half the constraint to that). A kernel thread\n",
             "// is at 81 otherwise, under the VM's pageout and compressor threads (91) and the high thread calls (93). The guest's\n",
             "// scheduler only: xnuhost's vCPUs stay SCHED_OTHER Linux threads. One line per device, at its first start.\n",
             "void DroidVMAudioDevice::oneiosRealtime() {\n",
             "    if (!oneios_audio_rt) return;\n",
             "    thread_time_constraint_policy_data_t policy;\n",
             "    policy.period = uint32_t(absolute(PeriodFrames));\n",
             "    policy.computation = uint32_t(absolute(PeriodFrames / 2));\n",
             "    policy.constraint = uint32_t(absolute(PeriodFrames));\n",
             "    policy.preemptible = TRUE;\n",
             "    const kern_return_t kr = thread_policy_set(current_thread(), THREAD_TIME_CONSTRAINT_POLICY,\n",
             "                                               reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);\n",
             "    if (kr == KERN_SUCCESS) { const uint32_t n = oneios_audio_rt_set + 1; oneios_audio_rt_set = n; }\n",
             "    else { const uint32_t n = oneios_audio_rt_refused + 1; oneios_audio_rt_refused = n; }\n",
             "    if (oneiosRealtimeSaid && kr == KERN_SUCCESS) return;\n",
             "    oneiosRealtimeSaid = true;\n",
             "    if (kr == KERN_SUCCESS)\n",
             "        IOLog(\"DroidVMAudio: %s engine: realtime in the guest (period 5 ms, computation 2.5 ms, constraint 5 ms), its wait \"\n",
             "              \"without timer slop (oneios-audio-rt=1)\\n\", uid);\n",
             "    else\n",
             "        IOLog(\"DroidVMAudio: %s engine: thread_policy_set refused the time constraint (0x%x): kernel priority, its wait \"\n",
             "              \"without timer slop (oneios-audio-rt=1)\\n\", uid, kr);\n",
             "}\n",
             "\n",
             "// OneiOS (fix-audio-late): until the period's deadline. clock_delay_until waits with SYS_NORMAL urgency, which gives a\n",
             "// kernel thread's timer the kernel tier's slop (an eighth of the wait, at most 1 ms, more at a user idle level);\n",
             "// SYS_CRITICAL has none. oneios-audio-rt=0: clock_delay_until, as before.\n",
             "void DroidVMAudioDevice::oneiosWait(uint64_t deadline) {\n",
             "    if (!oneios_audio_rt) { clock_delay_until(deadline); return; }\n",
             "    if (mach_absolute_time() >= deadline) return;\n",
             "    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(&oneios_audio_rt), THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n",
             "                                     deadline, 0);\n",
             "    thread_block(THREAD_CONTINUE_NULL);\n",
             "}\n")),
    (concat!("    retain();\n",
             "    int16_t *buffer = static_cast<int16_t *>(ring->getBytesNoCopy());\n"),
     concat!("    retain();\n",
             "    oneiosRealtime();   // OneiOS (fix-audio-late)\n",
             "    int16_t *buffer = static_cast<int16_t *>(ring->getBytesNoCopy());\n")),
    (concat!("        if (mach_absolute_time() > deadline + absolute(PeriodFrames)) droidvm_audio_late = droidvm_audio_late + 1;\n",
             "        else clock_delay_until(deadline);\n"),
     concat!("        // OneiOS (fix-audio-late): a period taken over a period late is its device's (the Actuator's apart: the counter\n",
             "        // line's periods are the speaker's and the mic's), and the wait has no timer slop (oneios-audio-rt).\n",
             "        if (mach_absolute_time() > deadline + absolute(PeriodFrames)) {\n",
             "            if (isActuator) oneios_actuator_late = oneios_actuator_late + 1;\n",
             "            else droidvm_audio_late = droidvm_audio_late + 1;\n",
             "        } else oneiosWait(deadline);\n")),
    ("    if (late > oneios_speaker_late_max) oneios_speaker_late_max = late;\n",
     concat!("    if (late > oneios_speaker_late_max) oneios_speaker_late_max = late;\n",
             "    // OneiOS (fix-audio-late): the late ones by how late.\n",
             "    if (late > 1000) oneios_speaker_late_1ms = oneios_speaker_late_1ms + 1;\n",
             "    if (late > 5000) oneios_speaker_late_5ms = oneios_speaker_late_5ms + 1;\n",
             "    if (late > 20000) oneios_speaker_late_20ms = oneios_speaker_late_20ms + 1;\n")),
    (concat!("    const uint64_t written = s->writeEnd;\n",
             "    oneios_speaker_lead_last = written;\n"),
     concat!("    const uint64_t written = s->writeEnd;\n",
             "    oneios_speaker_lead_last = written;\n",
             "    // OneiOS (fix-audio-late): the HAL had written this period only in part (its I/O thread late, not the engine).\n",
             "    if (written > done && written < done + PeriodFrames) oneios_speaker_short = oneios_speaker_short + 1;\n")),
    ("    if (oneios_speaker_ring > RingFrames) oneios_speaker_ring = RingFrames;\n",
     concat!("    if (oneios_speaker_ring > RingFrames) oneios_speaker_ring = RingFrames;\n",
             "    // OneiOS (fix-audio-late): oneios-audio-rt=0: the engines at kernel priority, their wait clock_delay_until's.\n",
             "    PE_parse_boot_argn(\"oneios-audio-rt\", &oneios_audio_rt, sizeof(oneios_audio_rt));\n")),
    // fix-audio-curve (2026-11-25): the speaker's volume curve. The phone (2026-11-24, out/session-logs/2026-11-24-mac-gpumem):
    // `speaker volume 70 of 128 (-29.0 dB ...)`, 79 (-24.5 dB), 100 (-14.0 dB), and each volume key press 7-8 steps
    // (3.5-4 dB) from 79 to 128: iOS (audiomxd: `Reconfiguring volume curve with dB range {min, max} and transfer
    // function 0`) spreads its volume evenly over the control's steps, so over -64..0 dB, linear, half its slider is
    // about -30 dB: quiet with the host at full scale. UniXNU-sheng (c8f92b2, hal/ShengAudioPlugIn.c `kMinDb`, `toDb`,
    // BSD-2-Clause-Patent; iPadOS 27.0.1 24A446, the same quietness) maps the volume s (0..1) to -36 x (1 - s)^2 dB: a
    // third of full volume -16 dB, half -9 dB. A range map of several ranges cannot give that curve here: the HAL's
    // scalar and audiomxd's curve are fractions of the dB range, so a step's dB would only move, not the volume's.
    // So oneios-audio-curve=1 (the default) keeps the steps even (the volume s is step / 128, as the phone showed),
    // reports the range as -36..0 dB (128 steps of 0.28125 dB: the curve's ends) and applies sheng's curve to the
    // step: the gain of step v is 10^(-36 x (1 - v/128)^2 / 20) (step 0 silent). oneios-audio-curve=0: -64..0 dB in
    // 0.5 dB steps, applied as reported (before). The step's applied dB goes to the log line of each change and, as it
    // stands, to OneiOSAudio.c's report (`speaker volume: ...`).
    ("    65536,\n};\nOSArray *oneiosControls(bool volume) {\n",
     concat!("    65536,\n};\n",
             "// OneiOS (fix-audio-curve): oneios-audio-curve=1 (default): the step's gain on UniXNU-sheng's curve (c8f92b2,\n",
             "// hal/ShengAudioPlugIn.c, BSD-2-Clause-Patent), -36 x (1 - step / 128)^2 dB, step 0 silent; 0: the table above.\n",
             "// (oneios_audio_curve and oneios_speaker_db10 are defined with the ring, extern \"C\": OneiOSAudio.c reads them.)\n",
             "const uint32_t oneios_volume_gain_sheng[OneiosVolumeSteps + 1] = {   // Q16: 65536 x 10^(-36 (1 - step/128)^2 / 20)\n",
             "    0, 1108, 1181, 1259, 1340, 1427, 1518, 1614, 1716, 1823, 1935, 2054, 2179, 2310, 2447, 2592,\n",
             "    2744, 2903, 3070, 3245, 3428, 3620, 3820, 4029, 4248, 4477, 4715, 4963, 5222, 5492, 5772, 6064,\n",
             "    6368, 6683, 7010, 7350, 7702, 8067, 8445, 8836, 9241, 9659, 10091, 10537, 10997, 11472, 11961, 12464,\n",
             "    12982, 13515, 14063, 14625, 15202, 15794, 16401, 17022, 17658, 18309, 18974, 19653, 20346, 21052, 21773, 22506,\n",
             "    23253, 24012, 24784, 25567, 26362, 27167, 27983, 28809, 29645, 30489, 31341, 32201, 33068, 33941, 34819, 35702,\n",
             "    36589, 37479, 38372, 39265, 40159, 41053, 41945, 42835, 43722, 44604, 45482, 46353, 47217, 48073, 48919, 49755,\n",
             "    50580, 51393, 52192, 52977, 53746, 54499, 55235, 55952, 56650, 57327, 57984, 58618, 59229, 59816, 60379, 60916,\n",
             "    61426, 61910, 62366, 62793, 63192, 63560, 63899, 64207, 64484, 64729, 64942, 65123, 65271, 65387, 65470, 65519,\n",
             "    65536,\n",
             "};\n",
             "const uint16_t oneios_volume_db10_sheng[OneiosVolumeSteps + 1] = {   // tenths of a dB below 0: 360 (1 - step/128)^2\n",
             "    360, 354, 349, 343, 338, 332, 327, 322, 316, 311, 306, 301, 296, 291, 286, 281,\n",
             "    276, 271, 266, 261, 256, 252, 247, 242, 238, 233, 229, 224, 220, 215, 211, 207,\n",
             "    203, 198, 194, 190, 186, 182, 178, 174, 170, 166, 163, 159, 155, 151, 148, 144,\n",
             "    141, 137, 134, 130, 127, 124, 120, 117, 114, 111, 108, 105, 102, 99, 96, 93,\n",
             "    90, 87, 84, 82, 79, 76, 74, 71, 69, 66, 64, 62, 59, 57, 55, 53,\n",
             "    51, 49, 46, 44, 43, 41, 39, 37, 35, 33, 32, 30, 28, 27, 25, 24,\n",
             "    23, 21, 20, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6,\n",
             "    6, 5, 4, 4, 3, 3, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0,\n",
             "    0,\n",
             "};\n",
             "uint32_t oneiosGain(uint32_t v) { return oneios_audio_curve ? oneios_volume_gain_sheng[v] : oneios_volume_gain[v]; }\n",
             "uint32_t oneiosDb10(uint32_t v) { return oneios_audio_curve ? oneios_volume_db10_sheng[v] : (OneiosVolumeSteps - v) * 5; }\n",
             "OSArray *oneiosControls(bool volume) {\n")),
    (concat!("        setNumber(range, \"start db value\", uint64_t(int64_t(-64) * (int64_t(1) << 32)), 64);\n",
             "        setNumber(range, \"integer steps\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"db per step\", uint64_t(1) << 31, 64);   // 0.5 dB\n"),
     concat!("        // OneiOS (fix-audio-curve): -36..0 dB in 0.28125 dB steps (the curve's ends), or -64..0 in 0.5 dB steps.\n",
             "        setNumber(range, \"start db value\", uint64_t(int64_t(oneios_audio_curve ? -36 : -64) * (int64_t(1) << 32)), 64);\n",
             "        setNumber(range, \"integer steps\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"db per step\", oneios_audio_curve ? uint64_t(0x48000000) : uint64_t(1) << 31, 64);\n")),
    ("    oneios_speaker_gain = oneios_volume_gain[v];\n",
     concat!("    oneios_speaker_gain = oneiosGain(v);   // OneiOS (fix-audio-curve): the curve's gain and dB\n",
             "    oneios_speaker_db10 = oneiosDb10(v);\n")),
    (concat!("        const uint32_t down = OneiosVolumeSteps - v;   // half dB below 0 dB\n",
             "        if (n <= 16 || n % 64 == 0)\n",
             "            IOLog(\"DroidVMAudio: speaker volume %u of %u (%s%u.%u dB, gain %u of 65536), change %u: iOS's volume, applied here \"\n",
             "                  \"(the host plays at full scale)\\n\", v, (unsigned)OneiosVolumeSteps, v == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n",
             "                  down / 2, down % 2 * 5, oneios_speaker_gain, n);\n"),
     concat!("        const uint32_t down = oneios_speaker_db10;   // OneiOS (fix-audio-curve): tenths of a dB below 0 dB\n",
             "        if (n <= 16 || n % 64 == 0)\n",
             "            IOLog(\"DroidVMAudio: speaker volume %u of %u (%s%u.%u dB, gain %u of 65536), change %u: iOS's volume, applied here \"\n",
             "                  \"(the host plays at full scale; curve %s)\\n\", v, (unsigned)OneiosVolumeSteps, v == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n",
             "                  down / 10, down % 10, oneios_speaker_gain, n,\n",
             "                  oneios_audio_curve ? \"sheng: -36 dB x (1 - v/128)^2, oneios-audio-curve=1\" : \"linear -64..0 dB, oneios-audio-curve=0\");\n")),
    ("    PE_parse_boot_argn(\"oneios-audio-rt\", &oneios_audio_rt, sizeof(oneios_audio_rt));\n",
     concat!("    PE_parse_boot_argn(\"oneios-audio-rt\", &oneios_audio_rt, sizeof(oneios_audio_rt));\n",
             "    // OneiOS (fix-audio-curve): oneios-audio-curve=0: the volume linear over -64..0 dB, as before 2026-11-25.\n",
             "    PE_parse_boot_argn(\"oneios-audio-curve\", &oneios_audio_curve, sizeof(oneios_audio_curve));\n",
             "    if (oneios_audio_curve > 1) oneios_audio_curve = 1;\n")),
    ("uint32_t oneios_speaker_ring = 1920;\n",
     concat!("uint32_t oneios_speaker_ring = 1920;\n",
             "// OneiOS (fix-audio-curve): oneios-audio-curve (1: UniXNU-sheng's curve, 0: linear -64 dB) and the applied dB of\n",
             "// the step iOS set, in tenths below 0 dB (OneiOSAudio.c's report reads both).\n",
             "uint32_t oneios_audio_curve = 1;\n",
             "volatile uint32_t oneios_speaker_db10;\n")),
    // oneios-audio-zero-step (default 0: S24 Ultra default unchanged; oneios-audio-zero-step=12 silences VirtualAudio's
    // -58 dB slider floor where its software mute has no DSP to act on) and the Mic's input data sources ('dsrc'/'ssrc':
    // VirtualAudio's RoutingHandler_PlaybackAndRecord_GenericConfig1 queries ['ssrc', 'inpt', 0] and fails the recording
    // route with AURemoteIO -10851 / Safari -66637 when the Mic publishes no 'dsrc' control).
    ("extern \"C\" { volatile uint64_t oneios_actuator_frames; }\n",
     "extern \"C\" { volatile uint64_t oneios_actuator_frames; void proc_selfname(char *, int); int proc_selfpid(void); }\n"),
    ("uint32_t oneios_audio_curve = 1;\n",
     concat!("uint32_t oneios_audio_curve = 1;\n",
             "// OneiOS (oneios-audio-zero-step): step floor silenced to gain 0 (default 0: only step 0 is silent;\n",
             "// oneios-audio-zero-step=N silences steps 0..N under either oneios-audio-curve=0 or 1).\n",
             "uint32_t oneios_speaker_zero_step = 0;\n")),
    ("uint32_t oneiosGain(uint32_t v) { return oneios_audio_curve ? oneios_volume_gain_sheng[v] : oneios_volume_gain[v]; }\n",
     "uint32_t oneiosGain(uint32_t v) { return v <= oneios_speaker_zero_step ? 0 : (oneios_audio_curve ? oneios_volume_gain_sheng[v] : oneios_volume_gain[v]); }\n"),
    ("                  \"(the host plays at full scale; curve %s)\\n\", v, (unsigned)OneiosVolumeSteps, v == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n",
     "                  \"(the host plays at full scale; curve %s)\\n\", v, (unsigned)OneiosVolumeSteps, oneios_speaker_gain == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n"),
    ("    if (oneios_audio_curve > 1) oneios_audio_curve = 1;\n",
     concat!("    if (oneios_audio_curve > 1) oneios_audio_curve = 1;\n",
             "    // OneiOS (oneios-audio-zero-step): default 0 (only step 0 silent); clamped to 0..127 so full volume stays audible.\n",
             "    PE_parse_boot_argn(\"oneios-audio-zero-step\", &oneios_speaker_zero_step, sizeof(oneios_speaker_zero_step));\n",
             "    if (oneios_speaker_zero_step >= OneiosVolumeSteps) oneios_speaker_zero_step = OneiosVolumeSteps - 1;\n")),
    (concat!("void oneiosVolume(int16_t *s, uint32_t n) {\n",
             "    const int32_t g = int32_t(oneios_speaker_gain);\n",
             "    if (g >= 65536) return;\n",
             "    for (uint32_t i = 0; i < n; i++) s[i] = int16_t((int32_t(s[i]) * g) >> 16);\n",
             "}\n"),
     concat!("void oneiosVolume(int16_t *s, uint32_t n) {\n",
             "    const int32_t g = int32_t(oneios_speaker_gain);\n",
             "    if (g >= 65536) return;\n",
             "    for (uint32_t i = 0; i < n; i++) s[i] = int16_t((int32_t(s[i]) * g) >> 16);\n",
             "}\n",
             "// OneiOS: the Mic's input data sources ('dsrc'/'ssrc'), as an iPhone's built-in microphone has them.\n",
             "// VirtualAudio's Recording route (RoutingHandler_PlaybackAndRecord_GenericConfig1) queries ['ssrc', 'inpt', 0]\n",
             "// and fails with AURemoteIO -10851 / Safari -66637 when the device publishes none. 24A446's HAL serves 'ssrc'\n",
             "// from the scope's 'dsrc' selector control ('slct' / 'dsrc' / 'inpt', multi-selector with items 'mc01'..'mc04').\n",
             "// Every ID maps to the single mono stream here; SetControlValue (sel 2) and SetMultiControlValue (sel 8) accept all.\n",
             "enum : uint32_t { OneiosMicSourceID = 2, OneiosMicSources = 4 };\n",
             "const uint32_t oneios_mic_source_ids[OneiosMicSources] = { 0x6d633031, 0x6d633032, 0x6d633033, 0x6d633034 };   // 'mc01'..'mc04'\n",
             "const char *const oneios_mic_source_names[OneiosMicSources] = { \"Bottom\", \"Front\", \"Back\", \"Bottom 2\" };\n",
             "volatile uint32_t oneios_mic_selected[OneiosMicSources] = { 0x6d633031 }, oneios_mic_selected_count = 1, oneios_mic_source_sets;\n",
             "// OneiOS (fix-mic-volume, 2026-12-04): the Mic's input volume, the Speaker's 'levl'/'vlme' control on the input\n",
             "// scope. 24A446's PhysicalDevice drops a device whose VolumeControl finds no \"hardware volume range\"\n",
             "// ([inpt/0], VolumeControl.cpp:74/79): the open session of 2026-12-03 (kernel with the 'dsrc' control above)\n",
             "// logged \"Device Mic does not support hardware volume range property [inpt/0]\" and put both of its controls on\n",
             "// the delete list, \"VirtualAudio_Devices (2)\" held the Speaker and the Actuator only, and no client ever ran the\n",
             "// Mic's StartIO (\"ONEIOS AUDIO: ... mic idle ... 0 captured\" for the whole boot). The Speaker needed the same\n",
             "// control on the output scope (fix-audio-volume, 2026-11-22). The step iOS sets lands here (SetControlValue,\n",
             "// sel 2, control ID 1) and is applied to the captured periods at the engine; the host records at full scale.\n",
             "volatile uint32_t oneios_mic_volume = 128, oneios_mic_gain = 65536, oneios_mic_volume_sets;\n",
             "OSArray *oneiosMicVolumeControl() {\n",
             "    OSDictionary *c = OSDictionary::withCapacity(12), *range = OSDictionary::withCapacity(4);\n",
             "    OSArray *list = OSArray::withCapacity(1), *map = OSArray::withCapacity(1);\n",
             "    if (c && range && list && map) {\n",
             "        setNumber(c, \"control ID\", OneiosVolumeID);\n",
             "        setNumber(c, \"base class\", 0x6c65766c);   // 'levl'\n",
             "        setNumber(c, \"class\", 0x766c6d65);        // 'vlme'\n",
             "        setNumber(c, \"scope\", 0x696e7074);        // 'inpt'\n",
             "        setNumber(c, \"element\", 0);\n",
             "        c->setObject(\"read only\", kOSBooleanFalse);\n",
             "        setNumber(c, \"value\", oneios_mic_volume);\n",
             "        setNumber(c, \"minimum value\", 0);\n",
             "        setNumber(c, \"maximum value\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"start int value\", 0);\n",
             "        setNumber(range, \"start db value\", uint64_t(int64_t(-64) * (int64_t(1) << 32)), 64);\n",
             "        setNumber(range, \"integer steps\", OneiosVolumeSteps);\n",
             "        setNumber(range, \"db per step\", uint64_t(1) << 31, 64);   // 0.5 dB\n",
             "        map->setObject(range);\n",
             "        c->setObject(\"range map\", map);\n",
             "        list->setObject(c);\n",
             "    }\n",
             "    OSSafeReleaseNULL(c); OSSafeReleaseNULL(range); OSSafeReleaseNULL(map);\n",
             "    return list;\n",
             "}\n",
             "OSArray *oneiosMicControls() {\n",
             "    OSArray *list = OSArray::withCapacity(1), *items = OSArray::withCapacity(OneiosMicSources), *value = OSArray::withCapacity(OneiosMicSources);\n",
             "    OSDictionary *c = OSDictionary::withCapacity(12);\n",
             "    if (list && items && value && c) {\n",
             "        setNumber(c, \"control ID\", OneiosMicSourceID);\n",
             "        setNumber(c, \"base class\", 0x736c6374);   // 'slct'\n",
             "        setNumber(c, \"class\", 0x64737263);        // 'dsrc'\n",
             "        setNumber(c, \"scope\", 0x696e7074);        // 'inpt'\n",
             "        setNumber(c, \"element\", 0);\n",
             "        c->setObject(\"read only\", kOSBooleanFalse);\n",
             "        c->setObject(\"multi-selector\", kOSBooleanTrue);\n",
             "        for (uint32_t i = 0; i < OneiosMicSources; i++) {\n",
             "            OSDictionary *item = OSDictionary::withCapacity(2);\n",
             "            OSString *name = OSString::withCString(oneios_mic_source_names[i]);\n",
             "            if (item && name) { setNumber(item, \"value\", oneios_mic_source_ids[i]); item->setObject(\"name\", name); items->setObject(item); }\n",
             "            OSSafeReleaseNULL(item); OSSafeReleaseNULL(name);\n",
             "        }\n",
             "        const uint32_t n = oneios_mic_selected_count < OneiosMicSources ? oneios_mic_selected_count : OneiosMicSources;\n",
             "        for (uint32_t i = 0; i < n; i++)\n",
             "            if (OSNumber *id = OSNumber::withNumber(uint64_t(oneios_mic_selected[i]), 32)) { value->setObject(id); id->release(); }\n",
             "        c->setObject(\"selectors\", items);\n",
             "        c->setObject(\"value\", value);\n",
             "        list->setObject(c);\n",
             "    }\n",
             "    OSSafeReleaseNULL(items); OSSafeReleaseNULL(value); OSSafeReleaseNULL(c);\n",
             "    return list;\n",
             "}\n",
             "// OneiOS (fix-mic-volume): the Mic's whole control list, defined after oneiosMicControls above (namespace\n",
             "// scope, like every other free function here; the members' definitions precede all of their callers):\n",
             "// the data sources ('dsrc') the HAL's recording route asks for and the input volume whose range decides\n",
             "// whether PhysicalDevice keeps the device at all.\n",
             "OSArray *oneiosMicAllControls() {\n",
             "    OSArray *list = oneiosMicControls();\n",
             "    if (OSArray *v = oneiosMicVolumeControl()) {\n",
             "        if (list) list->setObject(v);\n",
             "        v->release();\n",
             "    }\n",
             "    return list;\n",
             "}\n",
             "// One period of the mic's capture at the input volume's gain, in place (480 multiplies a 5 ms period; unity above).\n",
             "void oneiosMicGain(int16_t *s, uint32_t n) {\n",
             "    const int32_t g = int32_t(oneios_mic_gain);\n",
             "    if (g >= 65536) return;\n",
             "    for (uint32_t i = 0; i < n; i++) s[i] = int16_t((int32_t(s[i]) * g) >> 16);\n",
             "}\n")),
    ("    if (OSArray *a = oneiosControls(speakerEngine())) { e->setProperty(\"controls\", a); a->release(); }   // OneiOS: the speaker's volume\n",
     concat!("    // OneiOS: the speaker's volume; the Mic's input data sources ('dsrc'/'ssrc') and its input volume\n",
             "    if (OSArray *a = isInput ? oneiosMicAllControls() : oneiosControls(speakerEngine())) { e->setProperty(\"controls\", a); a->release(); }\n")),
    ("    uint32_t oneiosSetVolume(uint64_t value, IORegistryEntry *client);   // OneiOS: the speaker's volume control\n",
     concat!("    uint32_t oneiosSetVolume(uint64_t value, IORegistryEntry *client);   // OneiOS: the speaker's volume control\n",
             "    uint32_t oneiosSetMicSources(const uint32_t *ids, uint32_t count, IORegistryEntry *client);   // OneiOS: the Mic's input data sources\n",
             "    uint32_t oneiosSetMicVolume(uint64_t value, IORegistryEntry *client);   // OneiOS (fix-mic-volume): the Mic's input volume\n")),
    ("    }\n    return v;\n}\n",
     concat!("    }\n",
             "    return v;\n",
             "}\n",
             "\n",
             "// OneiOS: the Mic's selected input data sources, as the HAL sets them (SetControlValue: one; SetMultiControlValue:\n",
             "// a list, at most 4 kept). Every ID is accepted because all map to the single mono stream here; refusing an ID\n",
             "// would abort VirtualAudio's recording route. The first 16 changes are logged with the caller, then every 64th.\n",
             "uint32_t DroidVMAudioDevice::oneiosSetMicSources(const uint32_t *ids, uint32_t count, IORegistryEntry *client) {\n",
             "    const uint32_t n = count < OneiosMicSources ? count : OneiosMicSources;\n",
             "    bool changed = n != oneios_mic_selected_count;\n",
             "    for (uint32_t i = 0; i < n; i++) {\n",
             "        if (oneios_mic_selected[i] != ids[i]) changed = true;\n",
             "        oneios_mic_selected[i] = ids[i];\n",
             "    }\n",
             "    oneios_mic_selected_count = n;\n",
             "    if (OSArray *a = oneiosMicAllControls()) {\n",
             "        setProperty(\"controls\", a);\n",
             "        if (client) client->setProperty(\"controls\", a);\n",
             "        a->release();\n",
             "    }\n",
             "    const uint32_t sets = oneios_mic_source_sets + 1;   // no read of a volatile assignment (C++20)\n",
             "    oneios_mic_source_sets = sets;\n",
             "    if (changed && (sets <= 16 || sets % 64 == 0)) {\n",
             "        char list[OneiosMicSources * 5 + 1], who[24] = \"?\";   // 'mc01 mc02 ...'\n",
             "        uint32_t at = 0;\n",
             "        for (uint32_t i = 0; i < n; i++) {\n",
             "            if (i) list[at++] = ' ';\n",
             "            for (int shift = 24; shift >= 0; shift -= 8) {\n",
             "                const char c = char(ids[i] >> shift);\n",
             "                list[at++] = c >= ' ' && c <= '~' ? c : '?';\n",
             "            }\n",
             "        }\n",
             "        list[at] = 0;\n",
             "        proc_selfname(who, sizeof who);\n",
             "        IOLog(\"DroidVMAudio: mic: data sources %s (%u) set by %s[%d], set %u: all of them the one mono stream\\n\",\n",
             "              n ? list : \"none\", n, who, proc_selfpid(), sets);\n",
             "    }\n",
             "    return n;\n",
             "}\n",
             "\n",
             "// OneiOS (fix-mic-volume): the Mic's input volume through the HAL's SetControlValue, like the speaker's\n",
             "// oneiosSetVolume: the step clamped to 0..128, its gain for the engine, and the whole control list again (on the\n",
             "// device and the client: the HAL reads it through both). Applied to the captured periods at oneiosMicGain; the\n",
             "// first 16 changes are logged with the caller, then every 64th.\n",
             "uint32_t DroidVMAudioDevice::oneiosSetMicVolume(uint64_t value, IORegistryEntry *client) {\n",
             "    const int32_t asked = int32_t(uint32_t(value));\n",
             "    const uint32_t v = asked < 0 ? 0 : asked > int32_t(OneiosVolumeSteps) ? OneiosVolumeSteps : uint32_t(asked);\n",
             "    const bool changed = v != oneios_mic_volume;\n",
             "    oneios_mic_gain = oneios_volume_gain[v];\n",
             "    oneios_mic_volume = v;\n",
             "    if (OSArray *a = oneiosMicAllControls()) {\n",
             "        setProperty(\"controls\", a);\n",
             "        if (client) client->setProperty(\"controls\", a);\n",
             "        a->release();\n",
             "    }\n",
             "    if (changed) {\n",
             "        const uint32_t n = oneios_mic_volume_sets + 1;   // no read of a volatile assignment (C++20)\n",
             "        oneios_mic_volume_sets = n;\n",
             "        const uint32_t down = OneiosVolumeSteps - v;   // half dB below 0 dB\n",
             "        if (n <= 16 || n % 64 == 0) {\n",
             "            char who[24] = \"?\";\n",
             "            proc_selfname(who, sizeof who);\n",
             "            IOLog(\"DroidVMAudio: mic volume %u of %u (%s%u.%u dB, gain %u of 65536), change %u: iOS's input volume, \"\n",
             "                  \"applied here (the host records at full scale)\\n\", v, (unsigned)OneiosVolumeSteps, v == 0 ? \"silent, -\" : down ? \"-\" : \"\",\n",
             "                  down / 2, down % 2 * 5, oneios_mic_gain, n);\n",
             "        }\n",
             "    }\n",
             "    return v;\n",
             "}\n")),
    ("    case 2: {                                              // SetControlValue: the speaker's volume (OneiOS)\n",
     concat!("    case 2: {                                              // SetControlValue: the speaker's volume or Mic's data source (OneiOS)\n",
             "        if (device->isInput && a->scalarInputCount >= 2 && a->scalarInput[0] == OneiosMicSourceID) {\n",
             "            const uint32_t id = uint32_t(a->scalarInput[1]);\n",
             "            device->oneiosSetMicSources(&id, 1, this);\n",
             "            if (a->scalarOutputCount >= 1) { a->scalarOutput[0] = id; a->scalarOutputCount = 1; }\n",
             "            return kIOReturnSuccess;\n",
             "        }\n",
             "        if (device->isInput && a->scalarInputCount >= 2 && a->scalarInput[0] == OneiosVolumeID) {\n",
             "            const uint32_t v = device->oneiosSetMicVolume(a->scalarInput[1], this);   // OneiOS (fix-mic-volume)\n",
             "            if (a->scalarOutputCount >= 1) { a->scalarOutput[0] = v; a->scalarOutputCount = 1; }\n",
             "            return kIOReturnSuccess;\n",
             "        }\n")),
    ("    case 6: case 12:                                       // SetStreamActive, SetClientDescription\n",
     concat!("    case 8: {                                              // SetMultiControlValue: the Mic's data sources (OneiOS)\n",
             "        const uint32_t *in = static_cast<const uint32_t *>(a->structureInput);\n",
             "        if (!device->isInput || !in || a->structureInputSize < 4 || a->structureInputSize % 4 || in[0] != OneiosMicSourceID)\n",
             "            return kIOReturnBadArgument;\n",
             "        const uint32_t n = device->oneiosSetMicSources(in + 1, a->structureInputSize / 4 - 1, this);\n",
             "        if (uint32_t *out = static_cast<uint32_t *>(a->structureOutput)) {\n",
             "            const uint32_t room = a->structureOutputSize / 4, k = n < room ? n : room;\n",
             "            for (uint32_t i = 0; i < k; i++) out[i] = in[1 + i];\n",
             "            a->structureOutputSize = k * 4;\n",
             "        }\n",
             "        return kIOReturnSuccess;\n",
             "    }\n",
             "    case 6: case 12:                                       // SetStreamActive, SetClientDescription\n")),
    // fix-audio-crackle (2026-12-06): Safari YouTube Music crackling (S24 Ultra boot13: 110 HALS_OverloadMessage
    // safety violations, 99 Deadline-prior-to-Start errors, 54 partial HAL writes, 3 HALS_IORawClock re-anchors).
    //  1. Safari/WebKit requests a 4096-frame (85.33 ms) I/O buffer (`VirtualAudio_Device.cpp:3585`), which
    //     VirtualAudio_Device.cpp:4453 rejected (`IsValidIOBufferFrameSize` threw kAudioHardwareIllegalOperationError)
    //     because `oneios_speaker_ring = 1920` capped CoreAudio's max I/O buffer at `1920 * 0.375 = 720` frames (and
    //     even the boot-arg clamp capped at `RingFrames = 8192`, max 3072 < 4096). VirtualAudio left Speaker stuck at
    //     its 256-frame (5.33 ms) default, overflowing on every 6-16 ms hosted wakeup jitter. Raising the speaker ring
    //     default to 12000 frames (50 x 240 periods = 250 ms; `12000 * 0.375 = 4500`, capped by CoreAudio at 4096;
    //     boot-arg `oneios-audio-ring=` configurable 960..16384) lets media players use up to 4096 frames while
    //     low-latency callers (SpringBoard clicks at 256, Music at 1024, games) keep the smaller buffers they request.
    //  2. Raising Speaker's `output safety offset` from 240 (5 ms) to 480 frames (10 ms, stock `SafetyOffset`;
    //     boot-arg `oneios-audio-safety=`, clamped 240..4096) gives audiomxd 10 ms write-ahead margin so 5-9 ms wakeup
    //     jitter no longer leaves half-written zeroed periods (`54 written by the HAL only in part`).
    //  3. Publishing `{sampleTime, hostTime}` in `EngineStatus` with one 16-byte ARM64 `stp` (`oneiosPublishZeroStamp`)
    //     eliminates torn `(old sampleTime, new hostTime)` reads across vCPU preemptions that triggered
    //     `HALS_IORawClock::Update: Re-anchoring IO timeline. Sample time is not consecutive, host time is consecutive.`
    ("uint32_t oneios_speaker_ring = 1920;\n",
     concat!("uint32_t oneios_speaker_ring = 12000;\n",
             "uint32_t oneios_speaker_safety = 480;   // OneiOS (fix-audio-crackle): 10 ms safety offset (oneios-audio-safety=)\n")),
    ("    setNumber(e, \"output safety offset\", speakerEngine() ? PeriodFrames : SafetyOffset);   // OneiOS: written by the period's start\n",
     "    setNumber(e, \"output safety offset\", speakerEngine() ? oneios_speaker_safety : SafetyOffset);   // OneiOS (fix-audio-crackle): oneios-audio-safety= (default 480 = 10 ms)\n"),
    ("void DroidVMAudioDevice::oneiosSpeakerPeriod(uint64_t deadline, uint64_t done) {\n",
     concat!("// OneiOS (fix-audio-crackle): update {sampleTime, hostTime} in one 16-byte store pair (ARM64 LSE2 single-copy\n",
             "// atomic at 16-byte alignment; cannot be split by a vCPU preemption into old sampleTime + new hostTime).\n",
             "static inline void oneiosPublishZeroStamp(EngineStatus *s, uint64_t sampleTime, uint64_t hostTime) {\n",
             "    static_assert(__builtin_offsetof(EngineStatus, sampleTime) == 0 && __builtin_offsetof(EngineStatus, hostTime) == 8,\n",
             "                  \"EngineStatus zero-timestamp pair must be contiguous at offset 0\");\n",
             "    if (!s) return;\n",
             "#if defined(__aarch64__)\n",
             "    __asm__ volatile(\"dmb ish\\n\\tstp %0, %1, [%2]\\n\\tdmb ish\"\n",
             "                     :: \"r\"(sampleTime), \"r\"(hostTime), \"r\"(s)\n",
             "                     : \"memory\");\n",
             "#else\n",
             "    s->hostTime = hostTime;\n",
             "    __asm__ volatile(\"\" ::: \"memory\");\n",
             "    s->sampleTime = sampleTime;\n",
             "#endif\n",
             "}\n",
             "\n",
             "void DroidVMAudioDevice::oneiosSpeakerPeriod(uint64_t deadline, uint64_t done) {\n")),
    (concat!("        s->hostTime = startTime + absolute(wrap);\n",
             "        __asm__ volatile(\"dmb ish\" ::: \"memory\");\n",
             "        s->sampleTime = wrap;\n",
             "        __asm__ volatile(\"dmb ish\" ::: \"memory\");\n"),
     "        oneiosPublishZeroStamp(s, wrap, startTime + absolute(wrap));\n"),
    ("            s->hostTime = startTime + absolute(wrap);\n",
     "            oneiosPublishZeroStamp(s, wrap, startTime + absolute(wrap));\n"),
    ("            s->sampleTime = wrap;\n",
     "            (void)0;   // OneiOS (fix-audio-crackle): published atomically with hostTime above\n"),
    ("    if (oneios_speaker_ring > RingFrames) oneios_speaker_ring = RingFrames;\n",
     concat!("    if (oneios_speaker_ring > 16384) oneios_speaker_ring = 16384;\n",
             "    // OneiOS (fix-audio-crackle): oneios-audio-safety=FRAMES (240..4096; default 480 = 10 ms).\n",
             "    PE_parse_boot_argn(\"oneios-audio-safety\", &oneios_speaker_safety, sizeof(oneios_speaker_safety));\n",
             "    if (oneios_speaker_safety < PeriodFrames) oneios_speaker_safety = PeriodFrames;\n",
             "    if (oneios_speaker_safety > 4096) oneios_speaker_safety = 4096;\n")),
    (concat!("    IOLog(\"DroidVMAudio: speaker: ring %u frames (iOS's I/O buffer at most %u), safety offset %u, each period handed on as it \"\n",
             "          \"starts; output latency %u frames\\n\", oneios_speaker_ring, oneios_speaker_ring * 3 / 8, (unsigned)PeriodFrames, oneios_output_latency);\n"),
     concat!("    IOLog(\"DroidVMAudio: speaker: ring %u frames (iOS's I/O buffer at most %u), safety offset %u, each period handed on as it \"\n",
             "          \"starts; output latency %u frames\\n\", oneios_speaker_ring,\n",
             "          oneios_speaker_ring * 3 / 8 > 4096 ? 4096U : oneios_speaker_ring * 3 / 8, oneios_speaker_safety, oneios_output_latency);\n")),
    // fix-mic-capture (2026-12-06): end-to-end microphone capture fixes traced from Boot 13 iOS log:
    //  1. oneiosMicAllControls() previously called `list->setObject(v)` where `v` was an `OSArray*` from
    //     oneiosMicVolumeControl(), nesting `[dsrc_dict, [vlme_dict]]` instead of a flat `[dsrc_dict, vlme_dict]`
    //     array. CoreAudio's HALS_IOA2Device ignored the nested OSArray, causing Boot 13 to still log
    //     `VolumeControl.cpp:79 Device Mic does not support hardware volume range property [inpt/0]` and drop Mic
    //     from VirtualAudio (`VirtualAudio_Devices (2)` = Speaker + Actuator only). Flattening `v` into `list`
    //     exposes both 'dsrc' and 'vlme' dictionaries to CoreAudio.
    //  2. Raising Mic's ring buffer from RingFrames (8192, not a multiple of 240 and max I/O buffer 3072 < 4096)
    //     to `oneios_mic_ring = 12000` (50 x 240 periods = 250 ms; boot-arg `oneios-audio-mic-ring=` 960..16384)
    //     matches Speaker in duplex aggregate contexts (Voice Memos, Camera video, Safari WebRTC) and eliminates
    //     wrap-split bounce copies on Mic. `oneios-audio-mic-safety=` (default 480 = 10 ms, 240..4096) configures
    //     Mic's `input safety offset`.
    ("uint32_t oneios_speaker_safety = 480;   // OneiOS (fix-audio-crackle): 10 ms safety offset (oneios-audio-safety=)\n",
     concat!("uint32_t oneios_speaker_safety = 480;   // OneiOS (fix-audio-crackle): 10 ms safety offset (oneios-audio-safety=)\n",
             "uint32_t oneios_mic_ring = 12000;       // OneiOS (fix-mic-capture): 50 x 240 periods, matches Speaker in duplex contexts\n",
             "uint32_t oneios_mic_safety = 480;       // OneiOS (fix-mic-capture): 10 ms input safety offset (oneios-audio-mic-safety=)\n")),
    ("    ringFrames = speakerEngine() ? oneios_speaker_ring : RingFrames;   // OneiOS\n",
     "    ringFrames = speakerEngine() ? oneios_speaker_ring : isInput ? oneios_mic_ring : RingFrames;   // OneiOS (fix-mic-capture)\n"),
    ("    setNumber(e, \"io buffer frame size\", ringFrames);   // OneiOS: iOS's I/O buffer is at most 0.375 of it\n",
     concat!("    setNumber(e, \"io buffer frame size\", ringFrames);   // OneiOS: iOS's I/O buffer is at most 0.375 of it\n",
             "    if (isInput) setNumber(e, \"input safety offset\", oneios_mic_safety);   // OneiOS (fix-mic-capture)\n")),
    (concat!("OSArray *oneiosMicAllControls() {\n",
             "    OSArray *list = oneiosMicControls();\n",
             "    if (OSArray *v = oneiosMicVolumeControl()) {\n",
             "        if (list) list->setObject(v);\n",
             "        v->release();\n",
             "    }\n",
             "    return list;\n",
             "}\n"),
     concat!("OSArray *oneiosMicAllControls() {\n",
             "    OSArray *list = oneiosMicControls();\n",
             "    if (OSArray *v = oneiosMicVolumeControl()) {\n",
             "        if (list) {\n",
             "            for (unsigned i = 0; i < v->getCount(); i++)\n",
             "                if (OSObject *item = v->getObject(i)) list->setObject(item);\n",
             "        }\n",
             "        v->release();\n",
             "    }\n",
             "    return list;\n",
             "}\n")),
    ("    if (oneios_speaker_safety > 4096) oneios_speaker_safety = 4096;\n",
     concat!("    if (oneios_speaker_safety > 4096) oneios_speaker_safety = 4096;\n",
             "    // OneiOS (fix-mic-capture): oneios-audio-mic-ring=FRAMES (960..16384; default 12000), oneios-audio-mic-safety=FRAMES (240..4096; default 480).\n",
             "    PE_parse_boot_argn(\"oneios-audio-mic-ring\", &oneios_mic_ring, sizeof(oneios_mic_ring));\n",
             "    if (oneios_mic_ring < 4 * PeriodFrames) oneios_mic_ring = 4 * PeriodFrames;\n",
             "    if (oneios_mic_ring > 16384) oneios_mic_ring = 16384;\n",
             "    PE_parse_boot_argn(\"oneios-audio-mic-safety\", &oneios_mic_safety, sizeof(oneios_mic_safety));\n",
             "    if (oneios_mic_safety < PeriodFrames) oneios_mic_safety = PeriodFrames;\n",
             "    if (oneios_mic_safety > 4096) oneios_mic_safety = 4096;\n")),
    ("          oneios_speaker_ring * 3 / 8 > 4096 ? 4096U : oneios_speaker_ring * 3 / 8, oneios_speaker_safety, oneios_output_latency);\n",
     concat!("          oneios_speaker_ring * 3 / 8 > 4096 ? 4096U : oneios_speaker_ring * 3 / 8, oneios_speaker_safety, oneios_output_latency);\n",
             "    IOLog(\"DroidVMAudio: mic: ring %u frames (iOS's I/O buffer at most %u), input safety offset %u, flat controls ('dsrc' + 'vlme')\\n\",\n",
             "          oneios_mic_ring, oneios_mic_ring * 3 / 8 > 4096 ? 4096U : oneios_mic_ring * 3 / 8, oneios_mic_safety);\n")),
];

#[cfg(test)]
mod tests {
    use super::AUDIO;

    /// The numbers of one of the staged tables (`name` up to its closing brace).
    fn table(name: &str) -> Vec<u32> {
        let text: String = AUDIO.iter().map(|(_, r)| *r).collect();
        let start = text.find(name).unwrap_or_else(|| panic!("{name}"));
        let body = &text[start..];
        let body = &body[body.find("= {").unwrap() + 3..body.find("};").unwrap()];
        body.lines()
            .map(|l| l.split("//").next().unwrap())
            .flat_map(|l| l.split(','))
            .filter_map(|n| n.trim().parse().ok())
            .collect()
    }

    /// fix-audio-curve: the staged tables are UniXNU-sheng's curve, -36 x (1 - v/128)^2 dB, step 0 silent.
    #[test]
    fn the_volume_curve_is_shengs() {
        let gain = table("oneios_volume_gain_sheng[");
        let db10 = table("oneios_volume_db10_sheng[");
        assert_eq!((gain.len(), db10.len()), (129, 129));
        for v in 0..=128u32 {
            let db = -36.0 * (1.0 - f64::from(v) / 128.0).powi(2);
            let want = if v == 0 { 0 } else { (65536.0 * 10f64.powf(db / 20.0)).round() as u32 };
            assert_eq!(gain[v as usize], want, "gain of step {v}");
            assert_eq!(db10[v as usize], (-db * 10.0).round() as u32, "dB of step {v}");
        }
        // A third of full volume about -16 dB (sheng's comment), half -9 dB; the old curve's half was -32 dB.
        assert_eq!((db10[43], db10[64], db10[128]), (159, 90, 0));
        let old = table("oneios_volume_gain[");
        assert_eq!((old.len(), old[70], old[128]), (129, 2325, 65536));
    }

    #[test]
    fn zero_step_defaults_to_zero_and_works_with_curve() {
        let synthetic = std::fs::read_to_string(
            std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/kernelgen/golden/synthetic/audio.in"),
        )
        .unwrap();
        let staged = crate::build_oneios_audio::staged_text(synthetic).unwrap();
        assert!(staged.contains("uint32_t oneios_speaker_zero_step = 0;"), "S24 Ultra default must stay 0");
        assert!(staged.contains("PE_parse_boot_argn(\"oneios-audio-zero-step\", &oneios_speaker_zero_step, sizeof(oneios_speaker_zero_step));"));
        assert!(staged.contains(
            "if (oneios_speaker_zero_step >= OneiosVolumeSteps) oneios_speaker_zero_step = OneiosVolumeSteps - 1;"
        ));
        assert!(staged.contains("uint32_t oneiosGain(uint32_t v) { return v <= oneios_speaker_zero_step ? 0 : (oneios_audio_curve ? oneios_volume_gain_sheng[v] : oneios_volume_gain[v]); }"));
        assert!(staged.contains("oneios_speaker_gain == 0 ? \"silent, -\" : down ? \"-\" : \"\""));
    }

    #[test]
    fn mic_data_source_controls_and_selectors_are_staged() {
        let synthetic = std::fs::read_to_string(
            std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/kernelgen/golden/synthetic/audio.in"),
        )
        .unwrap();
        let staged = crate::build_oneios_audio::staged_text(synthetic).unwrap();
        for needle in [
            "enum : uint32_t { OneiosMicSourceID = 2, OneiosMicSources = 4 };",
            "0x6d633031, 0x6d633032, 0x6d633033, 0x6d633034",
            "setNumber(c, \"base class\", 0x736c6374);",
            "setNumber(c, \"class\", 0x64737263);",
            "setNumber(c, \"scope\", 0x696e7074);",
            "c->setObject(\"multi-selector\", kOSBooleanTrue);",
            "isInput ? oneiosMicAllControls() : oneiosControls(speakerEngine())",
            // fix-mic-volume: the input volume control and its set/gain paths
            "OSArray *oneiosMicVolumeControl() {",
            "setNumber(c, \"class\", 0x766c6d65);        // 'vlme'",
            "volatile uint32_t oneios_mic_volume = 128, oneios_mic_gain = 65536, oneios_mic_volume_sets;",
            "uint32_t DroidVMAudioDevice::oneiosSetMicVolume(uint64_t value, IORegistryEntry *client) {",
            "oneiosMicGain(at, captured * ch);",
            "a->scalarInput[0] == OneiosVolumeID) {",
            "if (OSArray *a = oneiosMicAllControls()) {",
            "a->scalarInput[0] == OneiosMicSourceID",
            "a->scalarInput[0] == OneiosMicSourceID",
            "case 8: {",
            "in[0] != OneiosMicSourceID",
        ] {
            assert!(staged.contains(needle), "missing staged mic fragment: {needle}");
        }
        assert!(
            staged.contains("if (OSObject *item = v->getObject(i)) list->setObject(item);"),
            "oneiosMicAllControls must flatten volume control dictionary into the controls OSArray"
        );
        assert!(
            !staged.contains("if (list) list->setObject(v);"),
            "oneiosMicAllControls must not nest OSArray inside OSArray"
        );
        for needle in [
            "uint32_t oneios_mic_ring = 12000;",
            "uint32_t oneios_mic_safety = 480;",
            "ringFrames = speakerEngine() ? oneios_speaker_ring : isInput ? oneios_mic_ring : RingFrames;",
            "if (isInput) setNumber(e, \"input safety offset\", oneios_mic_safety);",
            "PE_parse_boot_argn(\"oneios-audio-mic-ring\", &oneios_mic_ring, sizeof(oneios_mic_ring));",
            "PE_parse_boot_argn(\"oneios-audio-mic-safety\", &oneios_mic_safety, sizeof(oneios_mic_safety));",
        ] {
            assert!(staged.contains(needle), "missing staged mic capture fix fragment: {needle}");
        }
        let decl = staged.find("void proc_selfname(char *, int); int proc_selfpid(void);").unwrap();
        let call = staged.find("proc_selfname(who, sizeof who);").unwrap();
        assert!(decl < call, "proc_selfname/proc_selfpid must be declared before oneiosSetMicSources");
    }

    #[test]
    fn speaker_ring_safety_and_atomic_zero_stamp_are_staged() {
        let synthetic = std::fs::read_to_string(
            std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/kernelgen/golden/synthetic/audio.in"),
        )
        .unwrap();
        let staged = crate::build_oneios_audio::staged_text(synthetic).unwrap();
        for needle in [
            "uint32_t oneios_speaker_ring = 12000;",
            "uint32_t oneios_speaker_safety = 480;",
            "setNumber(e, \"output safety offset\", speakerEngine() ? oneios_speaker_safety : SafetyOffset);",
            "if (oneios_speaker_ring > 16384) oneios_speaker_ring = 16384;",
            "PE_parse_boot_argn(\"oneios-audio-safety\", &oneios_speaker_safety, sizeof(oneios_speaker_safety));",
            "if (oneios_speaker_safety < PeriodFrames) oneios_speaker_safety = PeriodFrames;",
            "if (oneios_speaker_safety > 4096) oneios_speaker_safety = 4096;",
            "static inline void oneiosPublishZeroStamp(EngineStatus *s, uint64_t sampleTime, uint64_t hostTime)",
            "stp %0, %1, [%2]",
            "oneiosPublishZeroStamp(s, wrap, startTime + absolute(wrap));",
            "oneios_speaker_ring * 3 / 8 > 4096 ? 4096U : oneios_speaker_ring * 3 / 8, oneios_speaker_safety",
        ] {
            assert!(staged.contains(needle), "missing staged audio crackle fix fragment: {needle}");
        }
        // Both Speaker (oneiosSpeakerPeriod) and Mic/Actuator (run) must publish zero-stamps atomically.
        assert_eq!(staged.matches("oneiosPublishZeroStamp(s, wrap, startTime + absolute(wrap));").count(), 2);
        // Also verify against the real pinned DroidVMAudio.cpp if present, and confirm staged.sha256 agrees.
        let real_path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../../../../external/UniXNU-droidvm/package/DroidVMAudio.cpp");
        if real_path.exists() {
            use sha2::{Digest, Sha256};
            let real = std::fs::read_to_string(&real_path).unwrap();
            let staged_real = crate::build_oneios_audio::staged_text(real).unwrap();
            assert_eq!(staged_real.matches("oneiosPublishZeroStamp(s, wrap, startTime + absolute(wrap));").count(), 2);
            assert!(staged_real.contains("uint32_t oneios_speaker_ring = 12000;"));
            let sum: String = Sha256::digest(staged_real.as_bytes()).iter().map(|b| format!("{b:02x}")).collect();
            let entry = format!("{sum}  {}  oneios-audio/DroidVMAudio.cpp", staged_real.len());
            let sha_file = std::fs::read_to_string(
                std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/kernelgen/golden/staged.sha256"),
            )
            .unwrap();
            assert!(sha_file.lines().any(|l| l == entry), "update staged.sha256 line to: {entry}");
        }
    }
}
