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

## The iOS 16 kernel (asoft/ios16-fix-kernel 25cd947, the 0.2.0 pin)

The pin is hosted16-kernel-kit-20H392.tar.gz (sha256 0d1e1231fae4...), xnu.macho 62028587, kernel.kc a5b1df2e (k11-fix of /root/asoft-ios16m). Its link inputs are
`/root/asoft-ios16m/k11-fix/link-fix/inputs.txt` (`ios16-objs.txt` here: the same objects, the twelve of the deleted appstore-line folder taken from
/root/asoft-watch/core15, /root/wc-kern14 and core-e-a, each checked against that record's hash). `link-ios16.sh` links them as the watch's link15.sh does
(relink-dev.sh with link.filelist.i16, the corecrypto stand-in) with the objects' mtimes put back (`oso-mtimes-of.py` reads them from the pinned xnu.macho into
`ios16-mtimes.txt`): with the record's display archive (f06b9c89) it gives xnu.macho 62028587 again, byte for byte; with the new archive (96f24b4d, the one of
the watch kernel: the display sources of the two branches are the same) xnu.macho 81caa453 and kernel.kc a2b80047 (`kcjob-ios16.sh`, tag hosted16; the job on the
unchanged kit gives a5b1df2e). `mkkit-ios16.sh` makes the kit. Not run: the guest.
