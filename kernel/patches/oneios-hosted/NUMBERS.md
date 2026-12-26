# One series for the iOS 27 and the macOS kernel

`series` in this folder lists the hosted patches of both kernels once. The iOS 27 kernel (OS profile
`ios-27.0.1-24A446`) applies the 82 patches of the iOS 27 tree; the macOS kernel (OS profile `macos-27.2.1-26B131`)
applies the 83 patches of the macOS kernel cmb14, less the two its own series already carries (see below). The patches
that only one kernel has are left out of the other by that profile's `device-series-skip`
(`kernel/unixnu/profiles/os/PROFILE/device-series-skip`), which `kernel/build-hosted.sh` reads for both profiles (it read it
for the macOS profile only before). The order of the patches of one kernel is the order of `series`.

Where each version came from:

- iOS 27: `af739c6` (`asoft-hosted` main) + `0aebcee` (vsync lock, branch `asoft-vsync-lock-020`) + `b495f6d` (branch `asoft-ram`).
- macOS: `512e2d0` (branch `asoft/macos-kernel-cmb14`).

## Patch numbers

No number is used by two different patches. The patches that moved:

| old (where) | new | file |
|---|---|---|
| macOS 0077 | 0101 | 0101-macos-user-va.patch |
| macOS 0078 | 0102 | 0102-shared-region-holder.patch |
| macOS 0079 | 0103 | 0103-busy-page-owner.patch |
| macOS 0080 | 0104 | 0104-sr-part-release-source.patch |
| macOS 0081 | 0105 | 0105-decmpfs-verify-copy.patch |
| macOS 0082 | 0106 | 0106-macos-data-jobs.patch |
| macOS 0083 | 0107 | 0107-uiomove-text-original.patch |
| macOS 0084 | 0108 | 0108-macos-jobs-after-seed.patch |
| macOS 0085 | 0109 | 0109-exec-fail-log-macos-jobs.patch |
| macOS 0086 | 0110 | 0110-macos-relock-at-boot-cleared.patch |
| macOS 0087 | 0111 | 0111-deny-exec-lskdd.patch |
| macOS 0088 | 0112 | 0112-stand-in-launch-constraints.patch |
| macOS 0089 | 0113 | 0113-uiomove-text-original-phys-uio.patch |
| macOS 0090 | 0114 | 0114-macos-relock-every-loginwindow-plist.patch |
| macOS cmb15 0101 (asoft/mac-cmb15 f884bec) | 0115 | 0115-macos-xprotect-jobs-off.patch |
| macOS cmb15 0102 | 0116 | 0116-macos-shutdown-keeps-root-mounts.patch |
| macOS cmb15 0103 | 0117 | 0117-macos-time-zone.patch |
| (new, branch asoft/mac-halt, 2026-12-14) | 0118 | 0118-hosted-halt-restart.patch (both kernels) |
| iOS 27 0092 (branch asoft-ram) | 0170 | 0170-memory-report.patch |
| iOS 27 0093 | 0171 | 0171-balloon.patch |
| iOS 27 0094 | 0172 | 0172-jobs-cache.patch |
| iOS 27 0095 | 0173 | 0173-pressure-note.patch |

The files were renamed, their text was not changed (the patch bodies still say 0092 and the like in comments and log
lines of the kernel they patch: that is kernel text, not a file name). Everything else keeps its number: the patches both
kernels have (0001-0076, 0091), the iOS 27 patches 0077-0089 (the public `asoft-hosted` repository and the kits name them), the macOS
patches 0092, 0096, 0098, 0100. The numbers 0130, 0140-0154, 0160 and 0161 are used by the watchOS and iOS 16 branches of
`asoft-hosted` and are not used here.

| range | kernel |
|---|---|
| 0001-0076 | both (0013 and 0052 are in the macOS profile's skip list as before: its own OS series has the same change) |
| 0077-0089 | iOS 27 only |
| 0101-0114 | macOS only |
| 0091 | both |
| 0092, 0096, 0098, 0100 | macOS only |
| 0170-0173 | iOS 27 only |
| 0182 | both (this branch builds it for macOS) |
| 0183 | macOS only |
| 0184 | macOS only (with 0107 and 0113) |
| 0185 | macOS only (with 0109) |
| 0186 | the kernels with the sapd hook (0082, 0086, 0088): iOS 27, iOS 16, watchOS |
| 0187 | iOS 16 (with 0153; needs 0186) |

`not-applied/0090-node-trace.patch` (iOS 27 diagnostic, never in a series) and `hosttest/` (the iOS 27 App Store add-on's host test) came
from `kernel/asoft-patches/`.

## The four patches that had the same name and different text

One patch each now.

| patch | iOS 27 version | macOS version | the united patch | why it is safe |
|---|---|---|---|---|
| 0030-display-report | the report, no condition | the report inside `#if defined(XNU_NATIVE_LEGACY_DISPLAY) && XNU_NATIVE_LEGACY_DISPLAY`, an empty `hosted_display_report_start()` otherwise | the macOS patch with its condition changed to `#if !defined(XNU_NATIVE_LEGACY_DISPLAY) \|\| XNU_NATIVE_LEGACY_DISPLAY` | The macOS compile of `hosted_machine.c` has `-D XNU_NATIVE_LEGACY_DISPLAY=1` (compile record of the last full macOS build) and takes the report, as before. The iOS 27 compile record of the PC build (2026-11-19) has no such flag for `hosted_machine.c`: with the macOS patch's own condition an iOS 27 kernel built that way would have lost the report; with the new condition an absent flag takes the report, and only an explicit 0 (an OS profile whose `hosted-archives` leave the display out) takes the empty function. |
| 0072-process-call-trace | the call trace | the call trace plus `hosted_ct_stdio` (what a traced process writes to fd 1 and 2) | the macOS patch | The new function is called at the end of `hosted_calltrace`, which returns at its top when the boot argument `asoft-calltrace` is not set. Without the argument the iOS 27 kernel runs no new code. With it, a traced process's write(1\|2) also prints its text. |
| 0075-mach-trap-trace | same code | same code, hunk offsets and context follow 0072's extra lines | the macOS patch | It has to follow the 0072 it is applied after. |
| 0091-tpidr-el0-is-the-kernel-thread | `asoft hosted 0091` comments | `OneiOS hosted 0091` comments | the iOS 27 file | The code lines are the same; only the wording of three comments in `machine_routines.c` and `pcb.c` differs (the macOS source now says `asoft`). |

## The component files

`XNU_TARGET_OS_OSX` is defined in the compile command of the macOS-target kernel and not of the iOS one (the UniXNU patch
`kernel/patches/unixnu/0003-xnu-target.patch`; the compile records of both builds were read). A file that the two kernels had in two
versions is kept once. Where the versions differ, each side's lines are in a block that tests that macro:

```
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  ...macOS lines
#else /* united: iOS */
  ...iOS 27 lines
#endif /* united */
```

(`/* united: macOS only */` and `/* united: iOS only */` for lines only one version has.) `kernel/united-source.py extract FILE --system ios|macos`
prints the version of one kernel; it equals the original file byte for byte, and the preprocessed text (`gcc -E -P`
with `-DXNU_TARGET_OS_OSX=1 -DTARGET_OS_OSX=1`, and with `-DXNU_TARGET_OS_IOS=1`) of the united file equals that of the original. The
files:

| file | blocks | note |
|---|---|---|
| display/OneiOSDisplay.cpp | 18 | the two versions differed in 646 (iOS 27) and 335 (macOS) lines; the iOS 27 ones include the vsync lock of 0aebcee |
| net/OneiOSWifi.cpp | 16 | iOS 27: the scan record's time (TIMESTAMP); macOS: card capability 46 (scan done event) |
| hid/OneiOSHidInput.cpp | 9 | iOS 27: the buttons variant (`asoft-hid-buttons`) |
| hid/OriginalHidDeviceABI.h | 1 | macOS: the 23 padding slots (`OSMetaClassDeclareReservedUnused` 18-40) |
| keystore/OneiOSKeyStore.cpp | 8 | 15 iOS 27 and 60 macOS lines |
| gpu/OneiOSAdreno.cpp | 5 | macOS: the parent class name macro `ASOFT_GPU_PARENT_NAME` (default `IOAcceleratorES`, the iOS name) |
| storage/OneiOSHostedDisk.cpp | 36 | 100 iOS 27 and 144 macOS lines |
| storage/OneiOSHostedStorage.cpp | 5 | 4 iOS 27 and 28 macOS lines |
| audio/OneiOSAudio.c | 6 | three log lines (`ASOFT TIMER` on macOS, `ONEIOS TIMER` on iOS 27) |
| drivers/bluetooth/oneios_bt.c, oneios_bt_dev.c, oneios_bt_ios.c | 2, 10, 5 | the iOS 27 tree has the upstream version of the last two; macOS has the Bluetooth session's changes |
| drivers/bridge/oneios_bridge_proto.h | 2 | 39 and 32 lines against upstream, 7 lines apart |
| drivers/brightness/BacklightMode.inc, OneiOSBacklight.cpp, oneios_bl_request.h | 1, 42, 1 | iOS 27: the brightness work; macOS has the upstream files |

Taken from one side because the other side's file was the old one (it had not been changed there):
`display/legacy-display-24A446-v54.json`, `display/README.md`, `README.md`, `drivers/brightness/README.md`, `drivers/brightness/test_bl_request.c`
(iOS 27 side). `keystore/README.md` is the macOS file. `hid/README.md` is a three-way merge (no conflict).
`series` is this file's subject. The macOS-only files (`display/ASoftwareScaler*`, `hid/ASoftwareMacHid.cpp`, `hid/ASoftwarePointer.inc`,
`hid/OriginalHidDeviceABI-macos.h`, `gpu/OriginalAcceleratorABI-macos.h`, the `*-26B131-vma2.json` records) were not in the iOS 27 tree and
are not read when the iOS 27 profile is built (the records are named by the profile's `*-record` files).

The generator that builds the archives from these files (`tools/oneios-tool`, crates `oneios-kernel`) is joined the same way,
by OS record: the iOS 27 display edits (vsync lock, frame info, refresh range, scanout), the buttons descriptor and the iOS 27
transport edit set apply to the iOS 27 record; the macOS ones (`VIRTIO_DISPLAY`, the pointer device in the input transport) to the
macOS record. `staged/hid_transport.rs` has `HID_TRANSPORT` (macOS) and `HID_TRANSPORT_IOS`.

## Not carried over from the iOS 27 tree

`kernel/build-record/` (the scripts each iOS 27 kit was linked with, with one PC's paths), `sapd/`, `metal/`, `engine/` and the top level
`README.md` of `asoft-hosted`: they are records or other components, not inputs of the kernel build.

## Four kernels (watchOS and iOS 16 joined)

The tree builds four hosted kernels, one OS profile each (`kernel/unixnu/profiles/os/PROFILE`). The profile's `device-series-skip`
names the patches the kernel does not carry, its `system` file names the kernel for the display archive generator
(`ASOFT_SYSTEM`, exported by `kernel/build-hosted.sh`), and for watchOS and iOS 16 its `display-record` names the display record
from before slots 214 and 324 got their vsync names.

| system | profile (`ONEIOS_OS_PROFILE`) | patches it applies |
|---|---|---|
| iOS 27 | `ios-27.0.1-24A446` | 0001-0089, 0091, 0170-0173 (82) |
| macOS 27.2.1 | `macos-27.2.1-26B131` | 0001-0076 less 0013 and 0052, 0091, 0092, 0096, 0098, 0100, 0101-0114 (81) |
| watchOS 27.2 | `watchos-27.0.1-24A446` | 0001-0089, 0091, 0130, 0160, 0161 (81) |
| iOS 16 (userland 20H392) | `ios16-27.0.1-24A446` | 0001-0089, 0091, 0130, 0140-0155, 0160 (96) |

The watchOS and iOS 16 patches keep their numbers (0130 and 0160 are one file for both):

| patch | systems |
|---|---|
| 0130-root-is-cache-volume | watchOS, iOS 16 |
| 0140-hosted-ios16-registered-ports ... 0151-bootargs-clip, 0152-user-brk-message, 0153-exec-log, 0154-exit-log, 0155-container-fix | iOS 16 |
| 0160-timezone-link | watchOS, iOS 16 |
| 0161-asoft-memlimit | watchOS |

0155 is iOS 16's (oneios-container-fix); 0156-0159 and 0162-0169 are free. 0131 and 0162 of watchOS are not series patches: they are
the display component changes below. Sources taken (read-only fetches into this clone): `asoft/watch-hosted` 7fc4efe (first 0f3d0a7, then 0162 "b3a8 has two planes" and "a 10-bit frame copied by the CPU is told to the scanout"
were merged; the kernels in the table below were built before that merge, from 0f3d0a7) and `asoft/ios16-hosted` 137083a.
Both branches' `hosted-patches/series` are identical to iOS 27's, and every patch file of their 0077-0089 and 0091 is byte-identical
to iOS 27's (checked blob by blob).

### The iOS 16 series listed 0153, 0154 and 0155 twice

Its `asoft-patches/series` has `0153 0154 0155 0152 0153 0154 0155`. UniXNU's driver (`scripts/unixnu/patches.py`) refuses a patch that
appears twice, so that file cannot be applied by the build as written; their kernels are made by recompiling single objects
(`kernel/build-record`), which never reads the series. Listed once each, in either order (0152 first or last), the patches apply
without fuzz and give the same tree (`68b9f6f1...`, checked both ways). The united series lists 0152, 0153, 0154, 0155 once.

### Display component files, four ways

`display/OneiOSDisplay.cpp` is united four ways (`kernel/united-nway.py`): a line that not every kernel has is in a block
`#if defined(ASOFT_SYS_X) || ... /* united: ios27 macos */`, and the display archive compiles it with `-DASOFT_SYS_<NAME>=1`.
`united-nway.py check` shows that the extraction for each of the four kernels is byte for byte the original (iOS 27: af739c6 + 0aebcee;
macOS: cmb14; watchOS 0f3d0a7; iOS 16 137083a), and `united-nway.py cpp` that its preprocessed text with that define equals the
original's. The generator (`oneios-kernel`, `build_oneios_display.rs`) applies its staged edits by system:

| edit | iOS 27 | macOS | watchOS | iOS 16 |
|---|---|---|---|---|
| refresh range, vsync grid (LEGACY, VSYNC) | yes | no | yes | yes |
| vsync lock, frame info (VSYNC_LOCK, FRAME_INFO) | yes | no | no | no |
| stated dot pitch, 0131 (DOT_PITCH) | no | no | yes | yes |
| 10-bit packed frames, 0162 (PACKED10) | no | no | yes | no |
| refused-surface line, 0162 (REFUSED) | no | no | yes | no |
| half-float scanout (DISPLAY, VIRTIO_DISPLAY) | no | yes | no | no |
| display record | `legacy-display-24A446-v54.json` | `legacy-display-26B131-vma2.json` | `...-v54-novsync.json` | `...-v54-novsync.json` |

(`DISPLAY_IOS` is the probe edit list without the half-float lines: a first full iOS 27 build of the first united tree failed at the link
with `asoft_display_half_scanout` undefined; it was a bug of the first merge, fixed in 6309f8f.) The tests of both watchOS-side
additions came with the merge of `golden.rs` (23 golden tests pass); the golden header of the old record is
`OriginalLegacyFramebufferABI-novsync.h`. The documentation files are merged (display README) or taken as they were
(`kernel/IOS16.md`, `kernel/tests/asoft-*`, `hosttest/*`).

### Builds from this tree (2026-12-14, commit 1034bec), under the build lock

Recipe (all four the same): an overlay of the checkout on the path the older builds used (private mount namespace), `kernel/build-hosted.sh`
with `HOSTED_OUT=NAME ONEIOS_OS_PROFILE=PROFILE`, then the stand-in relink of the macOS session's `build-kitkernel.sh` (corecrypto stand-in
`kernel/stub/corecrypto_stub.c`, seal, hosted-fixup, seal). The external sources are the pinned ones (UniXNU-droidvm f9121cd and
NativeMobileDisplay ed08bd4), with `kernel/patches/external/*.patch` applied for macOS only.

| kernel | build with the real corecrypto | stand-in relink |
|---|---|---|
| macOS | 25,542,040 B f28b5b1a... | 25,217,344 B 6ec6dd1d... |
| iOS 27 | 24,895,000 B ebf2b02e... | 24,570,344 B c4fbee82... |
| watchOS | 24,899,520 B 3e382bb5... | 24,558,480 B d96f2461... |
| iOS 16 | 24,899,048 B 77886273... | 24,574,392 B f2df9bb1... |

macOS against the kit kernel of cmb14 (5ed106f1..., made from 512e2d0 the same way): same size; 45 of 48 sections identical; the others are
the version string (10 bytes in `__TEXT,__const`), the HMAC over the text (`__fips_hmacs`) and 12 bytes in `__TEXT_EXEC,__text`: the
`__LINE__` immediates of two functions in the hosted storage archive (`native_source_storage_parent` and `_start`), shifted by 12 lines
because `OneiOSHostedStorage.cpp` has the other kernel's lines in `#if` blocks now.
### Like-for-like control for iOS 27 (same recipe on both sides)

The old kits' kernels are relinks of a 2026-11-19 PC build, so they are no reference for the united tree. The control is the same full build
(`kernel/build-hosted.sh`, overlay, then the stand-in relink) of the ORIGINAL iOS 27 files: patches, component files, drivers and the
`oneios-tool` generator all from `asoft-hosted` af739c6 + 0aebcee (vsync lock) + b495f6d (RAM, old 0092-0095), put over the same scaffolding
(profile without a skip list, external sources pristine). "Without RAM" is the same with 0092-0095 left out.

| kernel | patch set | real corecrypto | stand-in relink |
|---|---|---|---|
| united tree, iOS 27 | af739c6 + 0aebcee + RAM (0170-0173) | 24,895,000 B ebf2b02e | 24,570,344 B c4fbee82 |
| control, original files | the same | 24,894,912 B fd5a5714 | 24,553,872 B 84d3f203 |
| control, original files | without RAM | 24,905,920 B | 24,548,496 B |

United against control (same patch set): 26 sections identical at real corecrypto and 23 at stand-in. The rest differ by the version string,
the HMAC over the text, and addresses that moved because of the code the united tree adds (`hosted_ct_stdio`, 1.7 KB, from the macOS 0072).
After masking pc-relative operands 12 functions differ (11 at stand-in), and `hosted_ct_stdio` is only in the united kernel:
`_hosted_calltrace`, `_unix_syscall`, `_unix_syscall_return`, `_arm_prepare_syscall_return`, `_machine_exception` (systemcalls.c: the 0072 and 0030
differences, the 59 lines of the source proof); `_native_source_storage_parent` and `_start` (`__LINE__` 91 against 55 in the united
OneiOSHostedStorage.cpp), `OneiOSBacklight::displayBrightness` (addresses only) and `AppleKeyStoreUserClient::externalMethod` (the united
keystore file's `__LINE__`s); `_vm_map_store_lookup`, `_vc_paint_char`, `__ccchacha20_xor` (constant-pool offsets moved with the data).

### Why the old kits' kernels differ from a full build

Control without RAM against the vsync-020 kit kernel (same patch set): 360 functions differ after masking, 8 only in the full build:
`hosted_calltrace_bt`, `hosted_calltrace_named`, `hosted_mach_trace_send/return`, `hosted_mt_body_lines`, `hosted_mt_raw_lines`,
`hosted_mt_rcvd_body`, `hosted_mt_rcvd_raw`. The kit kernel has no `asoft-calltrace-rawmsg` string (the full build has it) and 10 of the 25
`asoft-calltrace` strings: its objects predate 0075 (Mach trap trace) and 0076 (raw message), which are in the series. `_mach_syscall`,
`_thread_syscall_return`, `_hosted_calltrace` and `_machine_exception` differ in size for the same reason; `__bss` is 29 KB larger in the
full build. The other differing functions are address and constant-pool shifts that follow from that. So the old kits' objects are older than
the series' sources for 0075 and 0076; the united tree does not change that.

### Like-for-like controls for watchOS and iOS 16, and the 0.2.0 iOS 27 kits

Same recipe, original files of `asoft/watch-hosted` 7fc4efe and `asoft/ios16-hosted` 137083a (patches, components, drivers, generator; the iOS 16
series listed once) against the united tree. Both give the same picture as iOS 27: at stand-in 23 sections identical, 11 functions differ after
masking (12 at real corecrypto), `hosted_ct_stdio` only in the united kernel, and the 11 are the same ones as for iOS 27 (the 0072/0030 code of
systemcalls.c, the `__LINE__` of the storage/keystore files, address noise). watchOS: united 24,558,768 B (stand-in) against control 24,549,144 B;
the control kernels are in `/root/wt/kernel-one-out/ctlW` and `ctlI`.

The 0.2.0 iOS 27 kernel kits (test only, not uploaded): `D:\asoft-android\tmp-kernel-020\A` (this tree's iOS 27 profile, stand-in kernel c4fbee82,
kernel.kc f5aec514...) and `\B` (the old incremental recipe: m4's link with the vsync-020 display archive, c56fb109, kernel.kc a5bffcf8...); README.txt
in each. The kits differ from the pinned kit 5a1b537e only in kernel/xnu.macho; the kernel job's audit is the pinned kit's
(paired 2711, stub 93, unpaired 9, absent 1).

### macOS cmb15 (asoft/mac-cmb15 f884bec) taken in

The macOS branch's new 0101, 0102 and 0103 (kern_exec.c, vfs_subr.c, kern_exec.c) collide with the united macOS-only 0101-0114, so they are
0115, 0116 and 0117 here (bodies unchanged; their text still says 0101-0103), listed after 0100, skipped by the iOS 27, watchOS and iOS 16
profiles. `test_tz_name.c` is in this folder and `kernel/tests/host.sh` runs it on 0117. Source proof, macOS profile against f884bec's own series: 200
patches, no fuzz, 3 files and 8 lines differ (the same 0030/0091 classes as against cmb14). iOS 27, watchOS and iOS 16: the trees are the same
git tree ids as before (6ca3f36b, 3538cb60, a469dda1).

Build of the united macOS kernel with 0115-0117 (commit a553d9d, same recipe): real corecrypto 25,542,864 B `fc6b93ca...`, stand-in 25,218,184 B `4a5cda75...`
(`/root/wt/kernel-one-out/mac`, kept as `xnu-cmb15.macho` and `xnu-cmb15-stub.macho`; they replace the cmb14-equivalent kernels f28b5b1a and 6ec6dd1d of the same folder).
The macOS session's own cmb15 kit kernel did not exist when this was made (its job's `res-cmb15kit/ctl/xnu.macho` was empty), so the comparison with it is
still owed. Against the cmb14 kit kernel (5ed106f1) the stand-in kernel differs in 58 functions after masking, the new `asoft_jobs_disable_at` and
`asoft_tz_marker_write` and the kern_exec.c / vfs_subr.c functions the three patches change, plus the known `__LINE__` and address classes.

### 0118 hosted halt/restart (asoft/mac-halt fa03029, taken in as bba1293)

Applies to all four kernels (no skip list names it): it changes `IOPlatformExpert::haltRestart` in iokit/Kernel/IOPlatformExpert.cpp, under XNU_HOSTED, only
when `PE_halt_restart` is not set, which is the case in every hosted kernel of this tree. Paths: `kPEHaltCPU` -> `hosted_halt(XH_HALT_OFF)` (exit 0),
`kPERestartCPU` -> `hosted_halt(XH_HALT_RESTART)`; panic types and the rest still return -1. For iOS 27, watchOS and iOS 16 this replaces the
30 s "Halt/Restart Timed Out" panic of a guest-requested halt or restart. The engines of af739c6, watch-engine, ios16-engine, ios16-metal-engine and the macOS
tree all handle XH_HALT_RESTART alike (`guest_restart()` in main.c: start again in place, exit 3 after 8 tries without getting ready; XH_HALT_OFF exit 0);
fa0199a4 itself I could not find in any repository I can read.
Source proofs: the four series apply (macOS 201, iOS 27 177, watchOS 176, iOS 16 191 patches), and each tree differs from the one before only in IOPlatformExpert.cpp.
Builds (same recipe, new folders): macOS real 25,542,864 B `7a11be69...`, stand-in 25,218,184 B `ea2f2a3b...` (against 4a5cda75: 5 functions, all of
IOPlatformExpert.cpp); iOS 27 real 24,895,000 B, stand-in 24,570,344 B `6675ece6...` (against kit A's c4fbee82: the same 5 functions). Kit A2:
`D:\asoft-android\tmp-kernel-020\A2` (kernel.kc 95,780,864 B `495e4625...`).

### 0119 halt diagnosis (in the series, both kernels) and 0120 bounded wait (not in the series)

The guest's halt waits somewhere before `IOPlatformExpert::haltRestart`, where 0118 sits. Source reading (xnu-12377): `halt_all_cpus` prints "CPU halted" and
then calls `PEHaltRestart`; `PEHaltRestartInternal` arms the 30 s panic and calls `IOPMrootDomain::handlePlatformHaltRestart`, which does the NVRAM sync (it logs and
returns), messages the priority clients (synchronously), `notifySystemShutdown` (a worker per power-plane depth; every node that overrides `systemWillShutdown`
must acknowledge, no limit, a log line after 3 s), the platform halt/restart actions, and `quiescePowerTree` followed by `IOLockSleep(THREAD_UNINT)` with no limit.
Only after all of them does `haltRestart` run. A silent 30 s with kernel_task idle fits the quiesce wait best (the driver wait would have logged "still waiting on"
after 3 s). 0119 prints the phase markers and, at 5 s and at the timeout, the phase, the priority client, the workers' drivers and every power-plane node that is not at
rest, and the arm64 timeout panics with the phase. 
macOS stand-in with 0119: 25,219,224 B `2b27a217...`.

### 0120 bounded quiesce wait (in the series, all four kernels) and what the phone showed

Phone, macOS, 0119: PowerOff waits in 'Quiescing PM'; the priority clients, power plane drivers and halt/restart actions pass at once; the PM root node
(IORootParent) is in state 0, 12 power plane nodes and none not at rest; the quiesce request is queued and its callback never comes (PagingOff skips the
quiesce and passes). So `quiescePowerTree` is submitted and never executed. 0120: the quiesce wait ends after 2 s with one `asoft-halt: PM did not quiesce in 2000 ms`
line and 0119's dump, then `haltRestart` -> `hosted_halt` (0118). 0119's dump moved from 5 s to 1 s to fit. 0120 is a working behaviour, not the fix of the cause.
Reading of the cause (xnu-12377, IOServicePM.cpp), proved by the source and guessed by the logs: a quiesce request is executed on the root node only when the requests
queued for other nodes that are quiesce blockers (`IOPMRequest::isQuiesceBlocker`: target not the root node and not the root domain) have finished, because
`IOPMWorkQueue::queuePMRequest` attaches it behind them (`attachQuiesceRequest`, `attachNextRequest`). A blocked request does not show in a node's machine
state, so "no node not at rest" does not exclude it. The display driver's own notes (OneiOSDisplay.cpp, `oneios_display_power_on`) say that its first power request
(`changePowerStateToPriv(1)` in NativeLegacyDisplay::start) was never serviced either, on the PC and on the phone, since boot: that request is the likely blocker. Not
proved: dumping the work queue's blocked requests would show it. Nothing in `halt_all_cpus` or in the hosted layer stops other CPUs or the PM work loop before
`PEHaltRestart` (halt_all_cpus is one printf and the call; `hosted_halt` is only called by 0118 and the panic path), so the CPU-halt explanation is not supported by the source.

### 0182 16 KiB VM pages, for macOS, and 0183 (2026-12-22)

0182 is the iOS 27 line's file (asoft/g1-kernel-020-16k 7eca4a2), unchanged, and off without `asoft-vm-16k=1`. That commit had it in the macOS skip
file because no macOS kernel had been built with it. Alone it panics on macOS at 16 KiB: the commpage's text page (CONFIG_ARM_PFZ, macOS only) was put at
a random 4 KiB entry. 0183 puts it on a VM page boundary; it needs 0182 only in the sense that nothing changes at 4 KiB. No other macOS-only code writes
table entries itself. At 16 KiB 0104's part-slide branch is not taken, and 0105's read() guard (`alignment_size > PAGE_SIZE`) is off, so Apple's own
decompression path runs. Not booted with macOS.

### 0184 a read of a text-fixed page waits for its buffer (2026-12-23)

First start of macOS 27.2.1 at 16 KiB (S25, two starts of two): `exec: pid 2 failed 85: executable_path=/sbin/fsck`, then "boot task failure: fsck". Not fsck: the
loader hashes the first page of dyld at every exec, and gets it with read(). The host rewrites `mrs TPIDRRO_EL0` when a page is first run; dyld of 26B131 has two of them
at 0x31a8 and 0x31c4 (0x31fc and 0x3218 in the other arm64e slice), so in its first 16 KiB page but not in its first 4 KiB. 0107 gives read() the original words, through a
buffer it asked for with Z_NOWAIT; without one it gave the page as it is in memory. A 16 KiB buffer is not there early in a boot. The first program of a boot (launchd,
or newfs_apfs with a new Data store) reads dyld before it ran; the second one is refused. 0184 waits for the buffer instead.

The iOS 27, iOS 16 and watchOS kernels have no 0107: there a program whose first 16 KiB hold such a word can be started once per page-in. Scan of all main programs and
dyld (`firstpage/`): none in iOS 16.7.16, one in watchOS 27.2 (`/usr/libexec/logd`), see the note M1-16k-other-guests.md for iOS 27.

### 0185, 0186, 0187 the text of an exec is copied before a printf shows it (2026-12-23)

macOS 27.2.1 on the S25, exec-log=1, 80 s after the start, under memory pressure: "Kernel data abort" in `__doprnt`, called from the "exec: pid N failed E: PATH" line at the
end of `exec_activate_image` (0109), on the first byte of `imgp->ip_strings`. `execargs_alloc` takes that buffer from `bsd_pageable_map`, purgeable. `printf` reads a `%s`
argument under the log's lock, where a fault on a page that is not mapped cannot be resolved. One panic; the 11 other macOS logs at hand have 5 to 20 such lines each and
none. Why the page was not mapped at that moment is not established.

0185 copies the text to the stack first (at most 511 bytes, always terminated) and gives `printf` the copy. The buffer is in a function of its own, so
`exec_activate_image` does not carry it while it activates an image. The other lines that give `printf` a pointer into `ip_strings` print the leaf name, in kernels without
0109: the sapd hook's (0082, 0086, 0088), done by 0186, and 0153's (`asoft-exec-log=1`, on in the iOS 16 and iOS 7 sets), done by 0187. 0186 and 0187 are not built yet:
each profile's whole list was applied to the pristine sources, nothing more. The iOS profiles also leave out 0184 now, which sits on 0107 (an omission of 0184's commit).

Checked on the PC (qemu-user, macOS 27.2.1 at 16 KiB) with a test switch that is not in the series: it takes the text's page out of the kernel's map right before the line. The
old `printf` stops the kernel at the first program that fails (launchd.development), in `__doprnt`, on the first byte, as on the phone (the fault is a permission fault there,
a translation fault on the phone). With the copy the same boot prints its lines and goes on.

Not touched, wired memory: the "exec: pid N NAME" line and 0154 (`p_comm`, the exit reason's buffer).
