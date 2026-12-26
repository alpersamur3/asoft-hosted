# iOS 16.7.16 (20H392, iPhone10,3) on the hosted 24A446 kernel

Kernel patches 0140-0150 (`kernel/asoft-patches`), runtime `xh_ios16_*` (`engine/runtime/xnuhost/src/config.c`), loader `ramdisk1`.
Ported from OneiOS's iOS 16.5 (20F66) work (Akshay CM; the Galaxy A56 fork, Musicalista/OneiOS-A56). Every piece is off unless the
image set's manifest build is `20H392` (runtime) or its boot argument is given (kernel).

Evidence read on 2026-12-13 in the 20H392 restore file (iPhone10,3_16.7.16_20H392_Restore.ipsw): the SystemOS cryptex's
dyld_shared_cache_arm64 (42 sub-caches, extracted with `ipsw dyld extract`), the OS volume, the AppOS volume, DeviceTree.d22ap.

| Piece | 20H392 evidence |
|---|---|
| 0140 registered ports | libsystem_kernel `_mach_ports_register` sends msg id 3403 with one OOL descriptor, `_mach_ports_lookup` 3404 |
| 0142 IOMFB | `kern_SwapEnd` selector 5, 0x46c bytes at object+0x18; swap ID at record 0x50 (SwapBegin), surface IDs 0x54, layer masks 0x104/0x108, transforms 0x114 (SwapSetLayer), rectangles 0x64/0xc4, dirty region 0x250 (not copied); `kern_SupportedFrameInfo` selector 74, 1 scalar out |
| 0142 IOSurface | client info 0xa68 (0x68 + planes of 0x80); accessors at client +0x84 alloc size, +0x88 width, +0x8c height, +0x98 format, +0xa0 planes, plane at +0xd0 (offset +0xc, row bytes +0x10); selectors 34 and 7 take it; selector 13 takes 0x18 bytes, version halfword at 0x16 |
| 0145 HID | `IOHIDEventCreateWithBytes`: header 0x1c (attribute size +0x14, count +0x18), events back to back by their own size/type; digitizer = 0x68 (type size table); x/y/z IOFixed at 0x10/0x14/0x18; orientation type at 0x40. Pressure/aux/twist (0x34..0x3c) and the quality orientation values (0x44..0x58) are read as IOFixed (x 2^-16): upstream wrote floats for 20F66, 20H392 is written with IOFixed |
| 0146 grant | configd's entitlements have no `com.apple.networking.ionetworkstack.user-client`; it opens IONetworkStackUserClient |
| 0147 ls-keep | `/Applications/DisplayCal.app` has no Info.plist (143 apps) |
| 0149 slices | AppOS `webbookmarksd` is fat arm64 + arm64e; the cache is arm64 only |
| 0150 newfs | newfs_apfs getopt string `:b:ieo:q:r:s:v:ACDTWEF:G:PR:S:U:w` has no `x` |
| fixup CoreImage | `+[CIContext internalGLContextWithOptions:]` 0x1949e162c = `dyld_shared_cache_arm64.07` + 0xa162c; bytes `e30302aa 48462490` (20F66's adrp differed) |
| fixup QuartzCore | `___CADeviceUseVBL_block_invoke` 0x18836d0e4 reads CA_FORCE_TIMER; its `cset w8, lo` at 0x18836d154 = `dyld_shared_cache_arm64.03` + 0x15e1154 (20F66: 0x15e4684) |
| fixup keybagd | file offset 0xcf5c, `cbz x0, +0xc` (600000b4) after the string test that sets the flag at [x20+0x4a1]; the 20F66 offset was the same |
| product-id | D22AP DeviceTree `/product product-id` = fd079b29...e7eb (20 bytes) = 20H392 libMobileGestalt table entry |
| idle jobs | 9 of upstream's 11 launchd labels exist (no aonsensed, prngseedd) |

Not read (needs a boot or a 20F66 binary): see the report of the porting session.
