# Licences in this repository

Files are under the MIT License (`LICENSE`) unless the file itself or this page says otherwise. A file's own
`SPDX-License-Identifier` line wins.

| part | licence |
|---|---|
| `engine/`, `kernel/tool/`, `kernel/drivers/`, `kernel/hosted-patches/` driver sources, build scripts | MIT: OneiOS (`LICENSE.OneiOS`, Copyright (c) 2026 akshaynexus and OneiOS contributors) with ASoftware's changes |
| files with `SPDX-License-Identifier: BSD-2-Clause-Patent` | UniXNU contributors' code, BSD-2-Clause-Patent |
| files with `SPDX-License-Identifier: APSL-2.0` | Apple Public Source License 2.0 |
| `kernel/hosted-patches/*.patch`, `kernel/asoft-patches/*.patch`, `kernel/device/patches`, `kernel/patches/unixnu` | changes to Apple's XNU: each patch is under the licence of the file it changes (APSL 2.0 for XNU's own files). See `kernel/NOTICE.kernel` |
| `sapd/` sources | MIT (OneiOS's Rust port of ipatool's SAP engine, MIT) |
| the `sapd` program as built | links Unicorn 2.1.4 statically, so the built program is under GPL-2.0 (`sapd/COPYING.GPL-2.0`). Its complete source is `sapd/` here plus Unicorn 2.1.4 as published by its project, with `sapd/patches/unicorn-ios.patch` |
| `sapd/asoft/hooks/*.patch` | changes to two files of hakios-xnu-kernel (507298ae). hakios's README says MIT for its own work and its NOTICE.md says APSL-2.0 for the libraries put into Darwin's programs; OneiOS ships them as MIT |
| `gpu-host/` | LGPL-3.0-or-later (`gpu-host/LICENSES`); built with metal2vulkan's runtime (GPL-2.0-or-later or LGPL-3.0-or-later) |
| `nativemetal/` | a change to NativeMetal (MIT) |
| `metal/mesa-turnip-patches`, `metal/turnip-series` | changes to Mesa (MIT) |

Nothing of Apple's that is not open source is in this repository: no IPSW part, no kernelcache, no kernel extension,
no SDK. The `*-24A446-v54.json` files, `OriginalHidDeviceABI.h` and the tool's golden `*.S` files hold addresses, sizes
and slot numbers read from the iPhone18,2 24A446 kernelcache (no code), as OneiOS's repository does.

The parts of ASoftware iOS for Android 0.2.0 and where the source of each is: `SOURCES-0.2.0.md`. Their notices: `NOTICES-0.2.0.txt`. A Metal
plug-in as built holds metal2vulkan, so as a whole it is under GPL-2.0-or-later or LGPL-3.0-or-later, at the receiver's choice.
