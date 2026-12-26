# 0131: the display answers the dot pitch it was told

Not a patch of the XNU tree: the change is in the display driver (`../../hosted-patches/display/OneiOSDisplay.cpp`) and in
the generator that stages NativeLegacyDisplay.cpp (`oneios-tool kernel gen display`, `staged/display.rs` DOT_PITCH).
Boot argument `asoft-display-ppi=N` (72..1000 pixels per inch; xnuhost `--set ppi=N`).

Built 2026-12-13, in /root/asoft-watch (the PC build tree as overlays, as 0130):

- `g01-gen.sh` + `genenv.inc`: the display archive. Control first: the unmodified sources and tool give k2's archive
  5d3e6f95dcdb5bd5. New: 7a6ae6a9ae581393.
- `link3.sh kc|k3`: kc = k2's inputs again, must be link-k2/xnu.macho (cfcb0d50...: it was); k3 = + the new archive:
  xnu.macho b1f6b077df135f3b6fe48653a83940c514cf7300126fc23f14ccad1b3b4756c3.
- `vm.sh`: the app's kernel job in the helper VM: k3/kernel.kc, 93700096 bytes,
  sha256 739f6d5f4c7ced38cdb835404dfa1daadeab15b5889c7342aa5abb296e1f14fa (audit: 2711 paired, 0 failures).
- `kcslot.py`: slot 190 of NativeLegacyDisplay's vtable in the collection is the new getDotPitch (diversity 0x9cdc), which
  calls asoft_display_dot_pitch.
