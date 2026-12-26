// SPDX-License-Identifier: LGPL-3.0-or-later
// ASoftware, hosted kernel: the start of the reims-graphics Metal driver (the Mali route, G1), instead of NativeAdreno.
//
// What is linked (build_oneios_gpu.rs, reims/): upstream reims' accelerator and its user clients (kext/, LGPL-3.0-or-later, from
// reims-vgpu guest/kext/src), the device half of its control ring (kext/ReimsGraphics.cpp, upstream's functions cut out by line
// range), and this file: the platform device RgfxPlatformDevice (the provider upstream's PCI function was), the start, the class
// chains and the grant, as NativeAdreno's publish does them (DroidVMGpu.cpp publishMetal, OneiOSAdreno.cpp).
//
// The node (xnuhost, G1-D.md): /arm-io/reims-gpu, compatible reims-gpu,asoft; reg = 2 x {armio-relative address, size}: index 0 the
// register block (BAR 0), index 1 the region (not translatable through /arm-io's ranges: `reims-region` {absolute PA, size} is the
// region); droidvm,intid (u32) and droidvm,intids (4 x u32): the level SPIs the host drives; dma-coherent.
//
// Boot arguments: asoft-reims=0 leaves the driver off even with the node (NativeAdreno then runs as before).
//
// The start is on bsd_init's thread (the same hazard as OneiOSAdreno.cpp's: registering a class holds OSMetaClass's lock until
// postModLoad, which takes the kext lock).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <string.h>
#include "IOKit/pci/IOPCIDevice.h"
#include "ReimsGraphics.hpp"
#include "RgfxAccelerator.hpp"

#undef IOPCIDevice

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
bool OSMetaClassAdoptSuperclass(const char *className, const char *superName);   // droidvm-osmetaclass-adopt-superclass.patch
extern bool droidvm_gpu_sandbox_decides;                                           // droidvm-gpu-sandbox-first.patch
extern volatile uint32_t droidvm_gpu_chain;                                        // OneiOSAdreno.cpp's / DroidVMGpu.cpp's
bool oneios_adreno_parent_bound(void);                                             // OneiOSAdreno.cpp: the live parent is the bound one
extern const uint64_t oneios_adreno_parent_meta_link;                              // the generated bindings
void oneios_gpu_client_list(char *out, size_t size);                               // OneiOSAdreno.cpp
// RgfxAccelerator.cpp's static initializer, taken out of __mod_init_func (build_oneios_gpu.rs) and run here, after IOGPUFamily.
void oneios_reims_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_RgfxAccelerator.cpp");
extern char oneios_reims_accelerator_meta[] __asm__("__ZN15RgfxAccelerator10gMetaClassE");
// The generated IOSurface bindings (build_oneios_gpu.rs reims()): how many of the IOSurface kext's functions have an address.
extern const uint32_t oneios_reims_iosurface_bound, oneios_reims_iosurface_total;
extern const uint64_t oneios_reims_iosurface_mask;
}

OSDefineMetaClassAndStructors(RgfxPlatformDevice, IOService)

bool RgfxPlatformDevice::configure(uint64_t registersPA, uint64_t registersSize, uint64_t regionPA, uint64_t regionSize)
{
    registersMemory = IODeviceMemory::withRange(registersPA, registersSize);
    regionMemory = IODeviceMemory::withRange(regionPA, regionSize);
    return registersMemory && regionMemory;
}

IOMemoryMap *RgfxPlatformDevice::mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options)
{
    if (reg != kIOPCIConfigBaseAddress0 || !registersMemory) return nullptr;
    return registersMemory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | options, 0, 0);
}

IODeviceMemory *RgfxPlatformDevice::getDeviceMemoryWithRegister(UInt8 reg)
{
    if (reg == kIOPCIConfigBaseAddress0) return registersMemory;
    if (reg == kIOPCIConfigBaseAddress2) return regionMemory;
    return nullptr;   // BAR 4 and 5 (the shared-event and scanout spans): the node has none
}

void RgfxPlatformDevice::free()
{
    OSSafeReleaseNULL(registersMemory);
    OSSafeReleaseNULL(regionMemory);
    IOService::free();
}

// The hosted pmap's record of the region (0121-reims-region.patch): its pages are mapped as the GPU pool's are, into the kernel and tasks.
extern "C" uint64_t hosted_reims_base, hosted_reims_size;

namespace {
uint32_t gIntids[4], gIntidCount;
volatile uint64_t gStage;   // 1 node found, 2 nub, 3 device started, 4 chains adopted, 5 accelerator class registered, 6 accelerator started

struct Node {
    uint64_t registersPA, registersSize, regionPA, regionSize;
};

bool readNode(Node *node)
{
    DTEntry armio, entry;
    const void *value;
    unsigned size;
    uint64_t ranges[3], reg[4], region[2];
    if (SecureDTLookupEntry(nullptr, "/arm-io/reims-gpu", &entry) != kSuccess) return false;
    if (SecureDTLookupEntry(nullptr, "/arm-io", &armio) != kSuccess ||
        SecureDTGetProperty(armio, "ranges", &value, &size) != kSuccess || size != sizeof ranges) {
        IOLog("asoft-reims: the node is there but /arm-io has no usable ranges\n");
        return false;
    }
    memcpy(ranges, value, sizeof ranges);
    if (SecureDTGetProperty(entry, "reg", &value, &size) != kSuccess || size != sizeof reg) {
        IOLog("asoft-reims: the node has no reg of two ranges (size %u)\n", size);
        return false;
    }
    memcpy(reg, value, sizeof reg);
    if (reg[0] < ranges[0] || reg[1] < 0x1000 || reg[1] > ranges[2] || reg[0] - ranges[0] > ranges[2] - reg[1]) {
        IOLog("asoft-reims: the register range %#llx+%#llx is not inside /arm-io's\n", reg[0], reg[1]);
        return false;
    }
    node->registersPA = reg[0] - ranges[0] + ranges[1];
    node->registersSize = reg[1];
    if (SecureDTGetProperty(entry, "reims-region", &value, &size) != kSuccess || size != sizeof region) {
        IOLog("asoft-reims: the node has no reims-region {PA, size}\n");
        return false;
    }
    memcpy(region, value, sizeof region);
    if (!region[0] || (region[0] & 0x3fff) || region[1] < (1ull << 20) || (region[1] & 0x3fff)) {
        IOLog("asoft-reims: reims-region %#llx+%#llx is not page aligned or too small\n", region[0], region[1]);
        return false;
    }
    node->regionPA = region[0];
    node->regionSize = region[1];
    hosted_reims_base = region[0];
    hosted_reims_size = region[1];
    // One interrupt vector, edge (MSI style), no ack register (G1-A.md): SPI droidvm,intid alone; droidvm,intids (four lines) is not used.
    gIntidCount = 0;
    if (SecureDTGetProperty(entry, "droidvm,intid", &value, &size) == kSuccess && size == 4) {
        memcpy(gIntids, value, 4);
        gIntidCount = 1;
    }
    IOLog("asoft-reims: node found: registers %#llx+%#llx, region %#llx+%#llx, %u interrupt line(s)", node->registersPA, node->registersSize,
          node->regionPA, node->regionSize, gIntidCount);
    for (uint32_t i = 0; i < gIntidCount; i++) IOLog(" %u", gIntids[i]);
    IOLog("\n");
    return true;
}

// The processes that may open the accelerator: the render server and the list of droidvm-gpu-clients ("*" every process), as
// DroidVMGpu.cpp's grantedProcesses (NativeSandboxGrantProcess, the kernel's grant).
OSString *grantedProcesses()
{
    char names[256] = "backboardd";
    char clients[200] = {};
    oneios_gpu_client_list(clients, sizeof clients);
    {
        char *name = clients;
        for (char *at = clients;; ++at) {
            if (*at && *at != ',') continue;
            const bool last = !*at;
            *at = 0;
            if (!strcmp(name, "*")) return OSString::withCString("*");
            if (*name) {
                strlcat(names, ",", sizeof names);
                strlcat(names, name, sizeof names);
            }
            if (last) break;
            name = at + 1;
        }
    }
    return OSString::withCString(names);
}

// The accelerator's superclass link is the parent's link address until it is slid (OneiOSAdreno.cpp's parent slide, for this class).
struct MetaClassHead { void *vtable; void *reserved; const OSMetaClass *superClassLink; };
void slideParent(const OSMetaClass *live)
{
    MetaClassHead *meta = reinterpret_cast<MetaClassHead *>(oneios_reims_accelerator_meta);
    if (reinterpret_cast<uint64_t>(meta->superClassLink) == oneios_adreno_parent_meta_link) meta->superClassLink = live;
    if (meta->superClassLink != live) IOLog("asoft-reims: RgfxAccelerator's superclass is %p, expected %p\n", meta->superClassLink, live);
}

// The accelerator's start: on a thread of its own, not bsd_init's. Its start waits (up to 10 s) for IOSurfaceRoot to align the
// rows it lays out (setSurfaceLimits), and IOSurface's kext may not have published the root yet; the class registrations above
// stay on bsd_init's thread (the class-lock hazard, OneiOSAdreno.cpp).
RgfxPlatformDevice *gNub;
RgfxAccelerator *gAccelerator;
void startThread(void *, wait_result_t)
{
    RgfxAccelerator *accelerator = gAccelerator;
    RgfxPlatformDevice *nub = gNub;
    if (!accelerator->attach(nub) || !accelerator->start(nub)) {
        IOLog("asoft-reims: the accelerator did not start\n");
        accelerator->detach(nub);
        accelerator->release();
        return;
    }
    gStage = 6;
    IOLog("asoft-reims: accelerator published (it registers once the bundle is on disk): MetalPluginName %s\n",
          accelerator->getProperty("MetalPluginName") ? "set" : "not set");
}

bool publish(RgfxPlatformDevice *nub)
{
    kern_return_t status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if (status) {
        IOLog("asoft-reims: IOGPUFamily did not load: %#x\n", status);
        return false;
    }
    if (!oneios_adreno_parent_bound()) return false;   // logs
    // The user clients' chains as Apple's (before any exists): the sandbox profiles match a GPU user client by its chain.
    const bool userChain = OSMetaClassAdoptSuperclass("RgfxAcceleratorUserClient", "IOGPUDeviceUserClient");
    const bool eventChain = OSMetaClassAdoptSuperclass("RgfxSharedEventUserClient", "IOGPUDeviceUserClient");
    droidvm_gpu_sandbox_decides = userChain;
    gStage = 4;
    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!parent || parent->getClassSize() != 136) return false;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    oneios_reims_accelerator_static_init();
    slideParent(parent);
    status = OSMetaClass::postModLoad(handle);
    if (status) {
        IOLog("asoft-reims: the accelerator class did not register: %#x\n", status);
        return false;
    }
    gStage = 5;
    // The accelerator's chain as Apple's too (IOGPU, an IOAcceleratorES), before its first instance.
    const bool accelChain = OSMetaClassAdoptSuperclass("RgfxAccelerator", "IOGPU");
    droidvm_gpu_chain = (userChain ? 1u : 2u) | (accelChain ? 4u : 8u);
    IOLog("asoft-reims: class chains: user client %d, shared event %d, accelerator %d\n", userChain, eventChain, accelChain);
    RgfxAccelerator *accelerator = OSTypeAlloc(RgfxAccelerator);
    if (!accelerator || !accelerator->init()) {
        OSSafeReleaseNULL(accelerator);
        return false;
    }
    if (OSString *granted = grantedProcesses()) {
        accelerator->setProperty("NativeSandboxGrantProcess", granted);
        accelerator->setProperty("asoft-grant", granted);
        granted->release();
    } else {
        accelerator->setProperty("NativeSandboxGrantProcess", "backboardd");
    }
    // The keys Metal's discovery reads (MetalPluginName, MetalPluginClassName) are RgfxAccelerator::start's (setDriverKeys); this one
    // is OpenGL ES's renderer on the Metal device, as AGXAccelerator names it.
    accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
    gNub = nub;
    gAccelerator = accelerator;
    thread_t thread = nullptr;
    if (kernel_thread_start(startThread, nullptr, &thread) != KERN_SUCCESS) {
        IOLog("asoft-reims: no thread for the accelerator's start\n");
        return false;
    }
    thread_deallocate(thread);
    return true;
}
}  // namespace

extern "C" uint32_t oneios_reims_intids(uint32_t out[4])
{
    memcpy(out, gIntids, sizeof gIntids);
    return gIntidCount;
}

// Whether the node is there and the driver not switched off: the start condition (OneiOSGpu.cpp).
extern "C" bool oneios_reims_present(void)
{
    uint32_t off = 1;
    PE_parse_boot_argn("asoft-reims", &off, sizeof off);
    if (!off) return false;
    DTEntry entry;
    return SecureDTLookupEntry(nullptr, "/arm-io/reims-gpu", &entry) == kSuccess;
}

extern "C" void oneios_reims_start(void)
{
    Node node = {};
    if (!readNode(&node)) return;
    gStage = 1;
    IOLog("asoft-reims: IOSurface kext functions bound by address: %u of %u (mask %#llx)\n", oneios_reims_iosurface_bound,
          oneios_reims_iosurface_total, oneios_reims_iosurface_mask);
    RgfxPlatformDevice *nub = OSTypeAlloc(RgfxPlatformDevice);
    if (!nub || !nub->init() || !nub->configure(node.registersPA, node.registersSize, node.regionPA, node.regionSize) ||
        !nub->attach(IOService::getPlatform())) {
        IOLog("asoft-reims: no platform device\n");
        OSSafeReleaseNULL(nub);
        return;
    }
    nub->setName("reims-gpu");
    gStage = 2;
    ReimsGraphics *device = OSTypeAlloc(ReimsGraphics);
    if (!device || !device->init() || !device->attach(nub) || !device->start(nub)) {
        IOLog("asoft-reims: the device did not start\n");
        if (device) { device->detach(nub); device->release(); }
        return;
    }
    gStage = 3;
    if (!publish(nub)) IOLog("asoft-reims: no accelerator (stage %llu)\n", gStage);
}
