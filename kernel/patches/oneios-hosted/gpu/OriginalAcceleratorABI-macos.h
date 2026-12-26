// SPDX-License-Identifier: MIT
#pragma once
// The macOS 27.2.1 (vma2, 26B131) original accelerator base for NativeAdreno's AGXAccelerator: IOGraphicsFamily's
// IOAccelerator, read from the vma2 kernelcache (`oneios-tool prelink classes ... IOAccelerator`): 136 bytes, macOS
// IOService's 272 vtable slots, only 0, 1 (destructors) and 7 (getMetaClass) its own. The hosted kernel built for
// XNU_TARGET_OS_OSX has macOS's IOService, so the subclass's vtable matches it. Declares a real ancestry only: no
// original class, method, vtable or metaclass is replaced. The iOS twin is NativeMetal's OriginalAcceleratorABI.h.
#include <IOKit/IOService.h>
class IOAccelerator : public IOService {
 OSDeclareAbstractStructors(IOAccelerator)
};
static_assert(sizeof(IOService)==136 && sizeof(IOAccelerator)==136,"Qualified original accelerator base extent (macOS)");
