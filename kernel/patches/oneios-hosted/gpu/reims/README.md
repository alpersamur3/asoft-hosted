# reims-graphics Metal driver for the hosted iOS 27 kernel (G1, the Mali route)

Upstream reims' guest accelerator (`reims-vgpu` `guest/kext/src`, tree acb4725 + the 27 iDroid patches; LGPL-3.0-or-later OR
GPL-2.0-or-later, taken under LGPL-3.0-or-later: `LICENSES/`, `LICENSE.upstream`) built into `liboneiosgpu.a` (build_oneios_gpu.rs `reims()`),
as the driver of the platform node `/arm-io/reims-gpu` that xnuhost publishes with `asoft-gpu=remote`. Without the node NativeAdreno runs as before
(`OneiOSGpu.cpp`: `oneios_reims_present()`); `asoft-reims=0` turns it off with the node; `ONEIOS_GPU_REIMS=0` leaves it out of the build.

- `kext/`: upstream's accelerator files, unchanged but for the edits listed in `CHANGES.md`; `kext/ReimsGraphics.{hpp,cpp}` are ours: the device half
  of upstream's ReimsGraphics (control ring, lifecycle waiters, deferred answers, shared pipelines; the .cpp is upstream's functions cut out by line
  range, marked) as a plain IOService, no display.
- `shim/`: `OneiOSReims.cpp` (node, platform device `RgfxPlatformDevice` standing for the IOPCIDevice, class chains, grant, start),
  `RgfxNoDisplay.cpp` (the accelerator's scanout/IOAccel-surface members, answering "none"), `include/IOKit/...` (IOAccelerator -> IOAcceleratorES, IOPCIDevice
  -> RgfxPlatformDevice, as macros).
- `wire/`: the wire header (`reims_graphics_wire.h`), unchanged.
- `iosurface-24A446-v54.json`: the IOSurface kext's functions the accelerator calls, by address in the 24A446 kernelcache.
- `kext/` files not compiled here (display, GL, IOAccel surface, VT, pointer) are not copied, except `RgfxAcceleratorSurfaces.cpp` and `RgfxSurfaceUserClient.*`
  which are copied unchanged and not built.
