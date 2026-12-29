// The Speaker's volume on the host (2026-11-16). No Python original: the Python build compiled the transport unchanged.
/// DroidVMVirtioSnd.c's line that changes.
pub const AUDIO_TRANSPORT: &[(&str, &str)] = &[
    ("static const char *snd_bring_up(void) {\n",
     concat!("// OneiOS (staged/audio_transport.rs): the Speaker's volume on the host. xnuhost's virtio-snd has a word of its own behind the\n",
             "// configuration (offset 16: after jacks, streams, chmaps and controls). It reads \"VOL1\" when the host's back end carries the\n",
             "// volume; the devices (the staged DroidVMAudio.cpp) then write raw | steps << 16 there at each change and leave the samples at\n",
             "// full scale. One trapped load or store, no queue: from any thread, beside a chain in flight. Another virtio-snd reads 0 there.\n",
             "bool oneios_snd_host_volume(void);\n",
             "void oneios_snd_host_volume_set(uint32_t raw, uint32_t steps);\n",
             "bool oneios_snd_host_volume(void) { return snd.up && snd_read32(0x100 + 16) == 0x314c4f56; }\n",
             "void oneios_snd_host_volume_set(uint32_t raw, uint32_t steps) { if (snd.up) snd_write32(0x100 + 16, steps << 16 | (raw & 0xffff)); }\n",
             "\n",
             "static const char *snd_bring_up(void) {\n")),
];
