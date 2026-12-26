# Changes to upstream's files in kext/ (everything else is as upstream's acb4725 tree)

The generated/ours files: ReimsGraphics.hpp (replaced), ReimsGraphics.cpp (assembled from upstream ReimsGraphics.cpp lines 49-57, 75-83, 88-156, 235-401, 471-703,
830-833, 961-1062, 1391-1482, 3629-3748 plus our own start/stop/service/handleEvent).

- RgfxAccelerator.cpp: newDisplayPipe, newGLClient and newSurface answer kIOReturnUnsupported (display pipe, GL window clients and IOAccel surfaces are not carried);
  user client type 1 (iOS 27's IOGPU base, options in the high 16 bits) is the IOGPU device client (type 5 on macOS); every open is logged
  `asoft-reims: user client open: type ...`.
- RgfxAcceleratorContexts.cpp: `sysctlbyname("hw.memsize")` -> the kernel's `max_mem`.
- RgfxAcceleratorUserClient.{hpp,cpp}: the queue table (2048 x 8 bytes) is allocated at init: XNU asserts an OSObject class at most 16 KiB.
- RgfxBundlePaths.hpp: the bundle's paths on iOS: `/System/Library/Extensions/NAME.bundle/NAME` and `.../wire-version-N` (flat).
