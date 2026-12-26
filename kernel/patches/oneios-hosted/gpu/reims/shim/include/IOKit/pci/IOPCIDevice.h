// SPDX-License-Identifier: LGPL-3.0-or-later
// ASoftware, hosted iOS 27: the provider of upstream reims' kext is an IOPCIDevice. Ours is the platform node
// /arm-io/reims-gpu (OneiOSReims.cpp): RgfxPlatformDevice, an IOService that hands out the two memory ranges the way
// IOPCIDevice hands out BAR 0 (registers) and BAR 2 (the region). Upstream names are macros for it. Not Apple's IOPCIFamily.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
enum { kIOPCIConfigBaseAddress0 = 0x10, kIOPCIConfigBaseAddress1 = 0x14, kIOPCIConfigBaseAddress2 = 0x18,
       kIOPCIConfigBaseAddress3 = 0x1c, kIOPCIConfigBaseAddress4 = 0x20, kIOPCIConfigBaseAddress5 = 0x24 };
class RgfxPlatformDevice : public IOService {
 OSDeclareDefaultStructors(RgfxPlatformDevice)
public:
    bool setMemoryEnable(bool) { return true; }
    bool setBusMasterEnable(bool) { return true; }
    // BAR 0 mapped (uncached device memory): the registers. Others: null.
    IOMemoryMap *mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options = 0);
    // BAR 0 and BAR 2: the register block and the region (retained by the device). Others: null.
    IODeviceMemory *getDeviceMemoryWithRegister(UInt8 reg);
    bool configure(uint64_t registersPA, uint64_t registersSize, uint64_t regionPA, uint64_t regionSize);
    void free() override;
private:
    IODeviceMemory *registersMemory;
    IODeviceMemory *regionMemory;
};
#define IOPCIDevice RgfxPlatformDevice
