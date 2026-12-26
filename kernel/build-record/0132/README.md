# 0132: the watch's Digital Crown (kernel k15)

Not a patch of the XNU tree: the change is in the HID driver (`../../hosted-patches/hid`: `ASoftwarePointer.inc`, `OneiOSHidInput.cpp`,
`test_crown.c`, README "Crown") and in the generator that stages its sources (`oneios-tool kernel gen hid`: `staged/hid.rs`,
`staged/hid_transport.rs`, `build_oneios_hid.rs`). `../../asoft-patches/0132-crown-hid.patch` is the record of it against 3915a50.

Built 2026-12-17 in /root/asoft-watch (the PC build tree and toolchain as overlays, as 0130 and 0131), after the build's old base
(/root/asoft-kernel-nopc, /root/oneios-sms-kernel, /root/oneios-sync-1206) was deleted on 2026-12-16: k14's link was made again from
sources, every input checked against the hash k14's link recorded (`k14/link-k14/inputs.txt`), and the link as a whole against k14.

| Step | Script | Control | Result |
|---|---|---|---|
| the tool | `cargo build --release --offline` in `kernel/tool`, CARGO_TARGET_DIR copied from k8's | | `oneios-tool` of this commit |
| the archives of k14 again | `ns15.sh gen15.sh ARCHIVE TOOL_OF_K8 3915a50 ctl` (hid, storage, baseband, audio, drivers, net) | each equals k14's link input: hid 70f467ee, storage b128d020, baseband 135642e2, audio cd6be0a6, drivers 68938853, net ef647a03 | all six equal |
| the appstore line's objects | `ns15.sh core15.sh`: the PC build's sources, `rename-ours.py`, 0077-0089, the compile records | each of the 15 objects equals k14's input (vm_map 2b3380de ... kern_exit 7bec32cd) | all 15 equal |
| the link of k14 | `ns15.sh link15.sh k14f gen15-ctl` | k14's xnu.macho fd52c4fe | equal, byte for byte, with the 16 object mtimes (`oso-mtimes.txt`) put back: a linked kernel records each object's mtime (N_OSO) |
| the crown's archive | `ns15.sh gen15.sh hid TOOL 3915a50+0132 crown` | | liboneioshid.a 4d5c45a9 (k14: 70f467ee) |
| k15 | `ns15.sh link15.sh k15 gen15-crown` | the same inputs as k14 but that one archive | xnu.macho 835c6184ec84e83d47a8cc6aa95500a744991654e33b7a3487547cd402d8a48b, 24,545,352 B (k14: 24,542,568) |
| the kernel job | `kcjob15.sh` (the app's `asoft-setup kernel`, built for this PC by `build-setup.sh`, the arguments of HostedKernelJob.toolArgs for the watch) | on k14's kit it gives k14's kernel.kc 9928c356 | k15: kernel.kc c63c9529631035dce8d3ca8c0b22d7128f70a7682733eba0e28f6fcf95d626ad (95,764,480 B), kernel.kc.hashes 33d741aed6f368a3c2b6c6bbc37a13981a305b0abc33109fa879cf226aec847b, kernel.kc.binds.summary 029a631c... (`"unpaired":9,"paired":2711,"stub":93,"absent":1`, as k14: 0 audit failures) |
| the kit | `mkkit15.sh`: the files of the kit, xnu.macho and watch/xnuhost.conf (`mouse=1`) replaced, a tar as kits020/make.sh makes it | the recipe on the unchanged kit gives the kit's own bytes (bf19e9f9) | hostedwatch-kernel-kit-24S118-crown.tar.gz, 8,238,324 B, sha256 ce374964b4e75a16227580c7d545afff655182ddf66d32d1f9d25c97f6f228c5 |

Not run: the guest. The PC's qemu-user (/usr/bin/qemu-aarch64; the custom qemu 11.1.3 of the earlier watch runs was deleted with
/root/work/qemu-build) panics the arm64e kernel at once ("Undefined kernel instruction", k14's kernel.kc too), and the phone was
not touched. So the crown device has not been seen started, and a wheel step has not been seen to scroll a list.
