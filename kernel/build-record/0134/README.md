# 0134: 10-bit packed frames through the virtio-gpu scanout (watch kernel k16 candidate)

Not a patch of the XNU tree: the change is in the display's generator (`tool/.../staged/display.rs`: PACKED10's offer line, new PROBE10, SCANOUT's
new pairs; `build_oneios_display.rs`). A 10-bit frame ('w30r', 'l10r', plane 0 of 'b3a8') is offered to the virtio display like a BGRA one and sent
with SET_SCANOUT_BLOB's format 0x77333072 (extended range) or 0x6c313072 (unorm); the host (xnuhost `asoft/scanout-10bit-engine`) converts it.
The worker asks the host once at its start (the boot framebuffer shown as 'w30r', then B8G8R8X8 again): INVALID_PARAMETER from an old engine, or
`asoft-scanout-10bit=0`, or no blob scanout, keep the 0162 CPU conversion for good (`asoft-display:` lines in the log). A 10-bit frame the host fails
later turns the route off too.

Built 2026-12-19 on k15's inputs (the 0132 record), only `libNativeLegacyDisplay.late.a` replaced (f06b9c89 -> 96f24b4d: the objects of
DroidVMVirtioGpuDisplay, LegacyDisplayProbe and NativeLegacyDisplay differ, the bindings, GOP presenter and OneiOSDisplay are the same bytes):
`ns15.sh gen-display.sh display TOOL WORKTREE scan10` (gen15.sh with a display case), `ns15.sh link-scan10.sh scan10 gen15-crown OUTROOT` (link15.sh with that
archive), `mkkit-scan10.sh`, `kcjob-scan10.sh`. kernel.kc 64f57904b02418fe (95,764,480 B; k15 c63c9529), kernel.kc.binds.summary as k15's, 0 audit failures.
Not run: the guest.

## On the 0.2.0 watch kernel (k16, branch asoft/scanout-10bit-watch-k16)

The same change on k16 (9eafecd, 0133) = the kernel the 0.2.0 release pins: `link-scan10-k16.sh` is 0133/link16.sh with the display archive
taken from gen15-scan10 (DISPLAY_A), `mkkit-scan10-k16.sh` repacks the pinned nanosettings kit with the new kernel/xnu.macho, `kcjob-scan10-k16.sh`
is 0133/kcjob16.sh for the new kit. Controls: unchanged k16 link = xnu.macho 0752d53f (the pin), repack of the pinned kit = b27ed27a (the pin),
kernel job on the pinned kit = kernel.kc 35a68fb6 (the pin). New: xnu.macho 6e4e2b6b, kernel.kc 78b0da6e, only libNativeLegacyDisplay.late.a differs
(96f24b4d vs f06b9c89); every other link input is identical. Run through 0133/ns16.sh under flock /root/asoft-build.lock. Not run: the guest.
