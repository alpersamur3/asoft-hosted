# sapd on our iOS 27 (24A446) hosted set: build and delivery

What is here, on top of upstream OneiOS's `tools/sapd` (unchanged import + one fetch fix):

| folder | what |
|---|---|
| `scripts/ios-toolchain.sh` | my iOS user-space toolchain folder: copies of `scripts/ios` and a 58-file stub set that names `arm64-ios` beside `arm64e-ios` (the 24A446 stubs are made from an arm64e cache), and `rustup target add aarch64-apple-ios` |
| `scripts/unicorn-ios.sh` | Unicorn 2.1.4 + `tools/sapd/patches/unicorn-ios.patch`, static, arm64 iOS (upstream's cmake line) |
| `scripts/sapd-ios.sh` | `sapd-ios` (Rust `aarch64-apple-ios`, linked against the 24A446 stubs, signed ad hoc with `sapd-ent.plist`) and the two hook libraries (arm64e, clang 23, signed ad hoc) |
| `hooks/inject_store-conf-path.patch` | our one change to hakios's `inject_store.c`: the switch file is `/private/var/oneios/sapd/store.conf` (where the boot add-on can put it), not `/var/hakios-store.conf` |
| `hooks/inject_mescal-report-late-ams.patch` | our change to hakios's `inject_mescal.m`: its lines also reach sapd (`GET /hello`, `POST /hooklog`; a sandboxed daemon cannot be relied on to reach the console), and the AMS method swaps wait for AppleMediaServices when its classes are not loaded yet at the library's initialiser |
| `../../kernel/asoft-patches/0081-*.patch`, `0082-*.patch` | hosted kernel patches against `bsd/kern/kern_exec.c` of the kit's xnu-12377.121.6 tree (ports of upstream hosted 0121 and 0124), numbered on kit 8b7c683a (main line hosted 0080 = process-gone interrupts) |
| `../../kernel/asoft-patches/0083-*.patch` | ours: AMFI dyld policy answer for the gated daemons (`asoft-sapd-dyld-policy`, default on) and the `asoft-sapd-dyld:` / `asoft-sapd-hook:` / `asoft-sapd-lib:` kernel log lines (kern_exec.c, security/mac_base.c, kern_descrip.c, kern_mman.c) |
| `../../kernel/asoft-patches/0084-*.patch` | the rooted line's Messages migration mark (its hosted 0082, asoft-named), renumbered for the combined kit; `kernel/scripts/f01`-`f04` build that kit: kit 8b7c683a + 0081-0084 with rename-ours.py on the XNU sources and the rooted line's renamed archives |
| `../../kernel/asoft-patches/0085-*.patch` | ours: the MAC policies' answers for open / stat / file mmap of the hook libraries in gated daemons (`asoft-sapd-mac:` lines) and access to them unless `asoft-sapd-lib-allow=0`; scripts `f20`-`f24` |
| `../../kernel/asoft-patches/0086-*.patch` | ours, diagnostic: the same log-and-allow for read / getattr / getattrlist / fsgetpath / access / fcntl of the hook libraries, `asoft-sapd-mmap:` before and after each mmap() of one, `asoft-sapd-exec:` and `asoft-sapd-exit:` (status, exit reason) for gated daemons; scripts `f30`-`f34` |
| `../../kernel/asoft-patches/0087-*.patch` | ours: the App Store app (`AppStore`) on the default inject list; scripts `f40`-`f44` |
| `../../kernel/asoft-patches/0088-*.patch` | ours: 0085/0086's diagnostic lines only with `asoft-sapd-trace=1`; refusals always logged; scripts `f50`-`f54` (release kit e3ac3ff8) |
| `../../kernel/asoft-patches/0089-*.patch` | ours: LaunchServices' database kept only with the last boot's app file nodes (`asoft-ls-nodes`, default 1); scripts `f60`-`f65` (kit 5499d836) |
| `../../kernel/asoft-patches/hosttest/` | host test of the patches' pure parts (`oneios_service_addon.inc`) |
| `../../kernel/build-record/appstore/` | the scripts that rebuilt `kern_exec.o` from its compile record, relinked and ran the helper-VM kernel job (`e01`/`e03`/`e04`: the four objects of 0081-0083 on kit 8b7c683a) |
| `../addon/` | `sapd_addon.py`: merges the service files into a boot add-on and writes its CDHash list |

The scripts hold this PC's absolute paths (WSL `ios-emu`); they are the record of what was run, not a portable build.

## Compiler

clang 23 for everything arm64e: Ubuntu's default `clang` (18) writes arm64e objects without the versioned-ABI bit
(header cpusubtype `0x00000002`, linker warning "object file built with an incompatible arm64e ABI"); clang 23 writes
`0x80000002`, as the Metal plug-in's files have.

## Licences (what shipping each part obliges)

| part | licence | shipping it |
|---|---|---|
| `tools/sapd` (OneiOS's Rust port) | MIT (`LICENSE.OneiOS` at the top of this repository) | keep the notice |
| ipatool v2.7.0 `internal/sap` (what it is a port of) | MIT | keep the notice |
| Unicorn 2.1.4, linked statically into `sapd` / `sapd-ios` | GPL-2.0 (`COPYING`; parts LGPL-2 / glib) | the binary is a GPL-2.0 work: offer the complete corresponding source (Unicorn + the iOS patch + sapd + build scripts) with every copy |
| Rust crates in `Cargo.lock` | MIT / Apache-2.0 / ISC / BSD (ring: its own ISC-style + OpenSSL terms) | notices |
| hakios `inject_mescal.m`, `inject_store.c` at 507298ae | shipped as MIT, as OneiOS does and as hakios's README says of its own work. hakios's `NOTICE.md` says APSL-2.0 for "the libraries put into Darwin's programs", and its repository has no root LICENSE | keep the notices; our two changes to them are `hooks/*.patch` here, so the source of what is shipped is public either way |
| Apple's `CoreFP`, `CoreFP.icxs`, `CommerceKit`, `CommerceCore` (OS X 10.9 update) | Apple's software licence: no redistribution | never in a repository, kit, add-on or APK; `sapd` fetches them itself from Apple's CDN on the device (36 MB transferred, SHA-256 pinned) |

## Shown on a phone

2026-12-07, Galaxy S25, iOS 27 (24A446), rootless: with the App Store app on the inject list (kit 55aaf077 +
boot argument, then 0087) the hook loaded in the app and the AMS daemons, sapd signed (`signData 47 bytes -> sapd 501
bytes`), and Today and Search showed the catalogue, without an Apple ID. Sign-in, download and purchase were not tried.

`../../kernel/asoft-patches/hosttest/oneios_service_addon.inc` is the file the patches create, byte for byte (kept beside the test so
the test builds from the repository alone).
