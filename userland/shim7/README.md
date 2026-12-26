# liba7: iOS 7.1.2's IOSurface and IOMobileFramebuffer on today's kernel drivers

`liba7.dylib` (arm64, iOS 7.0, install name `/usr/lib/asoft7/slot8`) sits between the unchanged frameworks of the
iOS 7.1.2 shared cache and IOSurface.kext / IOMobileFramebufferLegacy of 24A446. The reference for what the kernel
takes is iOS 16.7.16's versions of the same two frameworks.

## How it gets in
No code is patched. The constructor registers an add-image callback and overwrites symbol pointer slots:

| image | pointers |
|---|---|
| IOSurface.framework | IOConnectCallMethod, IOConnectCallAsyncMethod, IOServiceOpen |
| IOMobileFramebuffer.framework | IOConnectCallScalarMethod, IOConnectCallStructMethod, IOConnectSetNotificationPort |
| every image | IOSurface(Client) GetSeed, GetSeedOfPlane, IsInUse, GetYCbCrMatrix, NeedsBindAccel(OnPlane), BindAccel(OnPlane) |

The third row exists because these read the kernel's shared page without a call, and today's page is laid out
differently. iOS 7's record points at a copy in iOS 7's layout; the copy is refreshed after every call about that
surface and on entry of those getters. Code inside IOSurface.framework that calls them directly, or a pointer
obtained with dlsym, sees the value of the last refresh.

The rebinding itself is in `a7_rebind.h`, shared with the GL engine in `gl/`.

## Build and test
    userland/shim7/build.sh [test|ios|all]      -> /root/ios7/shim/liba7.dylib

`test` builds `test/a7_test.c` for the PC (ASan + UBSan) over `a7_conv.h`. `ios` makes .tbd stubs from the cache
(`tbds.py`), compiles with clang-23 and links with cctools ld64 (`-adhoc_codesign`, so
`D:\ios7\tools\resign7.py` finds an LC_CODE_SIGNATURE).

## IOSurface selectors (iOS 7 -> today)
| iOS 7 | today | note |
|---|---|---|
| 0 create | 0 | + scalar parent id 0; drops IOSurfaceMemoryRegion, IOSurfaceBufferTileMode |
| 0 on a port | 34 {port} | base -1 -> 0 |
| IOServiceOpen type=id | 35 {id, 0} | returns the port |
| 1 release | trap 4, trap 5 | |
| 2, 4 lock [plane] | trap 2 (id, options, &seed) | no per-plane lock |
| 3, 5 unlock [plane] | trap 3 | |
| 6 lookup | 4 | |
| 7 YCbCr | 5 | |
| 8 / 9 wrap image / memory | 6 / 7 | |
| 11 set value | 9 | {id, 0, data}, 4-byte reply |
| 12 copy value(s) | 10 | reads all, picks the key; binary reply -> XML |
| 13 remove value | 11 | {id, 0, key} |
| 14, 15 bind accel [plane] | 12 | plane ignored |
| 16 limits | 13 | 0x18 bytes, first 0x14 handed back |
| 17 / 18 use count | trap 0 / 1 (id, 0) | |
| 20 / 21 notify | 17 / 18 | |
| 22 log, 23 purgeable | 19, 20 | |
| 24 set tiled, 25 is tiled | 22, local | |
| 26 timestamp, 27 tile format | 24, 25 | |
| 28 data value bytes | 26 | {id, 0, key} |

## IOMobileFramebuffer
The panel: IOServiceMatching("AppleCLCD") becomes "IOMobileFramebuffer" in every image (iOS 16's name for it).
Unchanged except: 3 gets two scalars (display size from 8); 5 is converted (0x138 -> 0x46c); 9 -> 72
{func, refcon, 5, 0}; 21 -> 72 {func, refcon, 0, 0}; 45, 46 answered locally; 49 -> 50 {v, 0}; notification port
type 0 -> 5, 1 -> 0, 2 and 3 ignored. Swap timestamps get (continuous - absolute) added, the vsync callback's
middle time gets it subtracted.

## Layouts
Surface (offsets in the kernel struct; iOS 7's record holds it at +8):

| field | iOS 16 / today | iOS 7 |
|---|---|---|
| base, shared page | 0x00, 0x08 | 0x00, 0x08 |
| extra word | 0x10 | none |
| id, alloc, width, height, bytes/row, offset | 0x18..0x2c | 0x10..0x24 |
| format, flush length, plane count | 0x30, 0x34, 0x38 | 0x28, 0x2c, 0x30 |
| bytes/element, element w, h | 0x40, 0x42, 0x43 | 0x38, 0x3a, 0x3b |
| cache mode, seed | 0x44, 0x48 | 0x3c, 0x40 |
| planes | 0x68 + n*0x80 (max 20) | 0x48 + n*0x28 (max 32) |
| plane: width, height, offset, bytes/row | +0, +4, +0xc, +0x10 | +8, +0xc, +0x14, +0x18 |
| plane: size, bpe, ew, eh | +0x14, +0x18, +0x1a, +0x1b | +0x10, +0x20, +0x22, +0x23 |
| plane: shared pointer, seed | none | +0, +0x24 |

Shared page: accel 8 -> 0, mask 0xa -> 4, seed 0xc -> 8, in use 0x18|0x1c -> 0xc, matrix 0x24 -> 0x10,
attribute bytes 0x28 -> 0x14.

Swap record:

| field | iOS 7 (0x138) | today (0x46c) |
|---|---|---|
| 3 timestamps | 0x00 | 0x00 |
| swap id | 0x18 | 0x50 |
| surface ids[4] | 0x1c | 0x54 |
| source rects[4] {x,y,w,h} | 0x2c | 0x64 |
| UI subregion[2] | 0x6c | none |
| UI edge mode, coverage | 0xac[2], 0xbc[2] | 0xa4[4], 0xb4[4] |
| destination rects[4] | 0xcc | 0xc4 |
| updated, disabled masks | 0x10c, 0x110 | 0x104, 0x108 |
| background, gamma table | 0x114, 0x118 | 0x10c, 0x110 |
| transform[4] | 0x11c | 0x114 |
| video edge alpha | 0x12c (u32) | 0x124 (8 x u16) |

## Not verified (nothing here has run in the guest)
- That the kernel takes XML property input (XNU's OSUnserializeXML takes both; iOS 16 sends binary).
- The form of the kernel's value reply (binary and XML are both handled).
- Meaning of the shared page words iOS 7 and 16 name differently, beyond the offsets their accessors read.
- Release = trap 4 then trap 5 (copied from iOS 16; what each does in the kernel is not read).
- Selector 50's second scalar; selector 3's two scalars being the display size.
- That the display driver accepts the converted swap (it wants one full-screen untransformed BGRA layer).
- CRC and HDCP notifications, IOSurfaceAccelerator (passed through), the wireless mirror display.
- iOS 7 reads nothing at the plane record's +0x10 and +0x1c and at struct +0x34 in the accessors read here.
- A dylib loaded late (dlopen) after IOSurface opened its connection cannot do the first mach-port lookup.
