# asoft-hosted

The sources behind iOS 27 in [ASoftware iOS for Android](https://github.com/alpersamur3/asoft-ios-android): the engine
that runs Apple's XNU kernel as a program on Android's Linux kernel, the changes to that kernel, the App Store's
signing service, and the recipe of the Metal plug-in.

It is built on [OneiOS](https://github.com/akshaynexus/OneiOS) (MIT, Copyright (c) 2026 akshaynexus and OneiOS
contributors): its tree at `c2d281a` (2026-11-13), with our changes and with hand ports of what OneiOS fixed up to
`6d824401` (2026-12-06). OneiOS has since moved its runtime to Rust; this tree stays on the C runtime. The kernel side
also stands on [UniXNU](https://github.com/UniXNU/UniXNU) and [Droid-VM](https://github.com/Droid-VM)'s forks of it, which
`kernel/pins.sh` names by commit. Names that begin with `oneios` in files, programs and kernel classes are OneiOS's and
are kept: the app and the kits refer to them.

This repository is not a product and has no releases. The app carries what is built from it.

| folder | what | goes into |
|---|---|---|
| `engine/` | xnuhost and its bridges (display, sound, network, modem, camera, sensors), C | `libxnuhost.so` and the helpers in the APK |
| `kernel/hosted-patches/` | OneiOS's hosted series for xnu-12377.121.6 (0001-0076) and the driver sources it adds, with our fixes | `kernel/xnu.macho` in the kernel kit |
| `kernel/asoft-patches/` | our part of the series (0077-0091), in order in `series` | the same |
| `kernel/drivers/`, `kernel/tool/` | the kernel drivers' sources and the tool that generates and prelinks (OneiOS's `oneios-tool`) | the kernel kit |
| `kernel/stub/` | the stand-in linked in place of Apple's source corecrypto, which may not be redistributed | `kernel/xnu.macho` |
| `kernel/build-record/` | the scripts each kit was linked with | nothing: a record |
| `sapd/` | the App Store's signing service (OneiOS's Rust port of ipatool's SAP engine), the Unicorn patch, our changes to the hook libraries | the boot add-on |
| `metal/` | the patches and the build script of the Metal plug-in's Turnip | the boot add-on |
| `gpu-host/` | the GPU process of a phone without Adreno | the APK |
| `nativemetal/` | our change to Droid-VM's NativeMetal | every system's Metal plug-in |

**0.2.0** has more systems, each with its own kernel or plug-in. [SOURCES-0.2.0.md](SOURCES-0.2.0.md) names the branch each part was
built from; the folders here are the 0.1.9.3 state, except `sapd/`, `gpu-host/` and `nativemetal/`.

## The engine

`engine/runtime/xnuhost`: `make build/android/xnuhost NDK=... SLIRP=...` (NDK r29, API 30; libslirp and its
dependencies by `engine/runtime/bridges/user/deps/build-deps.sh`; virglrenderer is fetched into the git-ignored
`engine/external/`). `make test` runs the host tests. Two tests named `patch && ours` read a kernel patch by OneiOS's
path and fail in this layout unless `./layout.sh` made the links.

## The kernel

The kernel in the app's kernel kit is Apple's open-source XNU (`xnu-12377.121.6`, APSL 2.0) with the patches named
in `kernel/NOTICE.kernel` and `kernel/pins.sh`, then `kernel/hosted-patches/series`, then `kernel/asoft-patches/series`.
Apple's closed kernel extensions are not part of it: each phone joins them to it from the IPSW it downloaded itself.

**We have never built this kernel from nothing.** The first build was OneiOS's recipe on a PC (`kernel/build-linux.sh`
at `c2d281a`). Every kit since was made on top of that build: the sources a patch changes were compiled again from
their own compile records and the kernel was linked again (`kernel/build-record/`, which holds one PC's paths). What
was checked is the last step: `kernel/build-record/series-check.sh` applies `asoft-patches/series` to the 29 files it
touches and gets, byte for byte, the sources the objects of kit `5a1b537e` were compiled from. So the patches here are
the complete source of our changes; a build from a clean clone is untested and will need work.

`./layout.sh` makes OneiOS's folder names as links for its scripts and its tool.

## sapd

`sapd/asoft/README.md` says how the service and the hook libraries were built and what each part's licence asks. The
built program links Unicorn 2.1.4, which makes it a GPL-2.0 program; its source is this folder and Unicorn 2.1.4 with
`sapd/patches/unicorn-ios.patch`. Apple's four files the service needs are not here and are never shipped: the service
fetches them from Apple on the phone. The scripts name `tools/sapd`, OneiOS's path for this folder.

Checked on 2026-12-09 from a fresh clone (`sapd/asoft/scripts/clean-clone-check.sh`, about 40 s and 220 MB on our PC):
Unicorn, `sapd-ios` and the two hook libraries come out byte for byte as shipped in the boot add-on, when the build
runs at the path the shipped one had (the program holds source paths; at another path the hook libraries are still
identical and `sapd-ios` differs in those bytes only by that cause, as far as we looked). From outside the clone the
build takes what is not ours to hold: Unicorn 2.1.4, hakios's three files at 507298ae, the crates of `Cargo.lock`,
clang 23, Apple's ld64 for Linux, a macOS SDK, and the stub set made from the phone's own iOS 27 dyld cache
(`sapd/toolchain/scripts/ios/make-tbds.py`). The script holds one PC's paths.

## Licences

`LICENSES.md`. In short: MIT, except the kernel patches (the licence of the XNU files they change, APSL 2.0), a few
BSD-2-Clause-Patent and APSL files marked as such, and the built `sapd` (GPL-2.0).

Not affiliated with Apple.
