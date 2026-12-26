// SPDX-License-Identifier: LGPL-3.0-or-later
// ASoftware, hosted iOS 27: upstream reims' RgfxAccelerator subclasses IOAccelerator (IOGraphicsFamily, macOS). The iOS
// collection has no IOAccelerator: its accelerator base is IOAcceleratorES (com.apple.iokit.IOGPUFamily), declared as
// external/NativeMetal/OriginalAcceleratorABI.h declares it (a plain IOService, 136 bytes; its constructor and base
// destructor are bound by gen/IOAcceleratorES-bindings, build_oneios_gpu.rs). The upstream name is a macro for it.
#pragma once
#include <IOKit/IOService.h>
class IOAcceleratorES : public IOService {
 OSDeclareAbstractStructors(IOAcceleratorES)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAcceleratorES) == 136, "Qualified original accelerator base extent");
#define IOAccelerator IOAcceleratorES
