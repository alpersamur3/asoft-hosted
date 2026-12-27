// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: the board's side of the display. The display itself is UniXNU's NativeMobileDisplay
// (NativeLegacyDisplay under the kernel collection's original IOMobileFramebufferLegacy), Droid-VM's board probe
// (LegacyDisplayProbe.cpp) and its virtio-gpu scanout client (DroidVMVirtioGpuDisplay.cpp), compiled by
// build-oneios-display.py. This file holds what the hosted guest adds around them:
//
//   - the two entries the kernel calls (bsd_init.c, CONFIG_XNU_NATIVE_LEGACY_DISPLAY): native_legacy_display_probe
//     after the graphics family is loaded, native_legacy_display_late_probe after bsd_autoconf. They run Droid-VM's
//     probe (compiled under other names) and say in the log how far it came.
//   - the parent class under xnuhost's slide. NativeLegacyDisplay's static initializer names its superclass by an
//     absolute symbol, whose value is the link address; the collection runs slid, so the superclass link gets the
//     live address before the module load ends (as kernel/patches/oneios-hosted/aes does for NativeAES), after the
//     live IOMobileFramebufferLegacy was compared with the bound one (address and instance size).
//   - the display's switches as defaults. Droid-VM passes them as boot arguments (offline-legacy-*, sheng-vsync);
//     here an absent one has the value the display needs, and boot argument oneios-display=0 turns all of it off.
//     NativeLegacyDisplay.cpp and the probe are compiled with PE_parse_boot_argn = oneios_display_boot_arg.
//   - the panel: the mode is the boot video's, which xnuhost makes the phone panel's native mode (1440x3120 on
//     the Galaxy S24 Ultra; --width/--height). xnuhost passes offline-legacy-unit-scale=N (its scale, 3 or 2: the
//     probe publishes or checks /chosen display-scale) and sheng-vsync=HZ (the panel's rate, 120: the vsync tick
//     and the refresh properties); the defaults below are for a kernel started without them.
#if defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: watchos ios16 */
//   - the panel's density (asoft-display-ppi=N, 72..1000 pixels per inch; xnuhost's --set ppi=N). The family answers the
//     framebuffer's dot pitch (IOMobileFramebufferGetDotPitch, and the physical size) through the virtual getDotPitch
//     (slot 190), which NativeLegacyDisplay overrides: it reads a `dot-pitch` property of its provider, and the provider
//     here is a plain nub made at runtime that has none (kIOReturnNotFound). Without a dot pitch MobileGestalt has no main
//     screen class (watchOS: "Screen class invalid", ClockFace aborts). native_legacy_display_probe stores the stated value
//     and staged/display.rs DOT_PITCH makes the override answer it first; absent, nothing changes (0131).
#endif /* united */
//   - what Droid-VM's generated support file gives the display (the default surface, the surface's allocation
//     size) and the hooks of boards this guest is not (boot progress, the DPU window, Adreno's fences).
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
//   - asoft-vsync: the vsync tick on the Android panel's vsync grid that xnuhost publishes (asoft-vsync-lock=1), at the
//     end of this file.
#endif /* united */
//
// The surface factory and allocation are Droid-VM's LegacyDisplaySupport27.cpp (build-droidvm-legacy-display.py,
// BSD-2-Clause-Patent).
#if defined(ASOFT_SYS_MACOS) || defined(ASOFT_SYS_IOS27) /* united: macos ios27 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#endif /* united */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
#include <IOKit/IOSharedDataQueue.h>
#endif /* united */
#include <IOKit/IOUserClient.h>
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#endif /* united */
#if defined(ASOFT_SYS_MACOS) || defined(ASOFT_SYS_IOS27) /* united: macos ios27 */
#include <kern/task.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#endif /* united */
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#if defined(ASOFT_SYS_MACOS) /* united: macos */
#include <libkern/c++/OSString.h>
#endif /* united */
#include <pexpert/pexpert.h>
#include <sys/proc.h>
// Offsets into the original family's objects, from the OS profile's display record.
#include "OriginalLegacyFramebufferOffsets.h"
// For the hosted kernel's display report (0030), which is compiled before this archive.
extern "C" const uint32_t oneios_display_power_offset = kLegacyPowerWord;

extern vm_offset_t vm_kernel_slide;
// The generated bindings (build-oneios-display.py): the parent metaclass's link address and instance size as numbers.
extern "C" const uint64_t oneios_display_parent_meta_link;
extern "C" const uint32_t oneios_display_parent_size;
extern "C" char oneios_display_native_meta[] __asm__("__ZN19NativeLegacyDisplay10gMetaClassE");

extern "C" {
// Droid-VM's probe, compiled under these names.
void oneios_native_legacy_display_probe(void);
void oneios_native_legacy_display_late_probe(void);
extern volatile uint32_t native_legacy_stage, native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
extern volatile uint32_t native_legacy_surface_found, native_legacy_dt_attached, native_legacy_object_size, native_legacy_parent_match;
extern volatile int native_legacy_meta_status, native_legacy_surface_status, native_legacy_unit_scale_status, native_legacy_pm_status;
extern volatile uint32_t native_legacy_chosen_scale, native_legacy_pm_stage;
extern volatile uint32_t native_legacy_pm_callbacks;
extern volatile uint64_t native_legacy_object;
extern volatile uint64_t native_legacy_gop_physical, native_legacy_gop_bytes;
extern volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
extern volatile uint32_t droidvm_virtio_display_state, droidvm_virtio_display_blob, droidvm_virtio_display_last_status;
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
extern volatile uint32_t droidvm_virtio_complete_on_post;
#endif /* united */
#if defined(ASOFT_SYS_MACOS) /* united: macos */
// The monitor (DroidVMVirtioGpuDisplay.cpp, NativeLegacyDisplay.cpp): the device's scanout 1, its picture's buffer, the second display object.
bool droidvm_virtio_display_external(uint32_t *width, uint32_t *height);
void droidvm_virtio_gpu_external_start(IOMemoryDescriptor *buffer, uint64_t stride, uint32_t width, uint32_t height);
extern volatile uint64_t droidvm_virtio_ext_frames, droidvm_virtio_ext_boot_frames, droidvm_virtio_ext_failures;
extern volatile uint32_t droidvm_virtio_ext_last_status;
IOService *native_legacy_external_allocate(uint64_t base, uint32_t width, uint32_t height, uint32_t hz);
void asoft_external_display_publish(IOService *display, uint32_t width, uint32_t height, uint32_t hz);
#endif /* united */

// 0 not started; 1 the parent class is the bound one; 0x40 no such class (no kernel collection); 0x41 turned off;
// 0x81 the live class is not the bound one. For a debugger and the log.
volatile uint32_t oneios_display_stage;
// Framebuffer user clients opened, swaps accepted and refused, frames by kind (0 CPU copy, 1 blank, 2 virtio scanout).
volatile uint32_t oneios_display_clients, oneios_display_swaps[2], oneios_display_frames[3];
#if defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: watchos ios16 */
// The panel's density in pixels per inch as the host stated it (asoft-display-ppi), 0 = not stated.
volatile uint32_t asoft_display_ppi;
#endif /* united */

void native_legacy_display_probe(void);
void native_legacy_display_late_probe(void);
#if defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: watchos ios16 */
bool asoft_display_dot_pitch(uint32_t *pitch);
#endif /* united */
boolean_t oneios_display_boot_arg(const char *name, void *value, int size);
bool oneios_display_parent_bound(void);
void oneios_display_parent_slide(void);
void oneios_display_client_seen(IOReturn status, int pid, uint32_t type, IOUserClient *client);
void oneios_display_frame_seen(unsigned kind, uint64_t width, uint64_t height);
void oneios_display_swap_seen(bool accepted, unsigned reason);
#if defined(ASOFT_SYS_WATCHOS) /* united: watchos */
void oneios_display_surface_refused(uint64_t width, uint64_t height, uint32_t format, uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes);
bool oneios_display_convert_packed10(volatile void *dst, uint64_t dstLength, uint64_t dstStride, const void *src, uint64_t srcLength,
                                     uint64_t srcStride, uint32_t width, uint32_t height, uint32_t format);
uint64_t oneios_display_plane0_stride(uint32_t format, uint32_t planes, uint64_t reportedStride, uint32_t width);
bool oneios_display_surface_fits(uint32_t format, uint32_t planes, uint32_t width, uint32_t height, uint64_t reportedStride,
                                 uint64_t allocation, uint64_t descriptorBytes);
#endif /* united */
}

static void oneios_display_power_on(void);
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
static void asoft_inner_display_create(void);
#endif /* united */
#if defined(ASOFT_SYS_MACOS) /* united: macos */
extern "C" __attribute__((weak)) void asoft_scaler_attach(void);
static void asoft_external_display_create(void);

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// macOS: the display's UUID for the touch screen. WindowServer names a built-in display by its CADisplay uniqueId
// (SkyLight GenerateClientUUIDForDisplay: SLCADisplay::is_builtin, vtable slot 0x1a8, takes [CADisplay uniqueId]; other
// displays get a random UUID kept in the Data volume's DisplayUUIDMappings), and QuartzCore's uniqueId is the framebuffer
// service's IOMFBUUID, which no built-in panel of this kernel collection sets. SkyLight's handle_digitizer_added drops a
// digitizer whose displayUUID names no display it knows ("digitizer service has no usable displayUUID"), and
// HSTouchHIDService matches a touch screen to the display service by the same string. So the display carries the UUID
// the built-in touch screen of ASoftwareMacHid (asoft-mac-touch=1) gives as its displayUUID: asoft-mac-display-uuid, by
// default Droid-VM's 44726F69-6456-4D00-0000-000000000001 (DroidVMDisplay sets the same on its display).
// Boot argument asoft-mac-display-uuid=0 leaves it out.
static void asoft_display_publish_uuid(void)
{
    IOService *display = reinterpret_cast<IOService *>(static_cast<uintptr_t>(native_legacy_object));
    if (!display || native_legacy_stage != 10) return;
    char uuid[40] = "44726F69-6456-4D00-0000-000000000001";
    PE_parse_boot_argn("asoft-mac-display-uuid", uuid, sizeof(uuid) - 1);
    if (!strcmp(uuid, "0")) return;
    if (strlen(uuid) != 36) {
        IOLog("oneios-display: asoft-mac-display-uuid \"%s\" is not a UUID string: no IOMFBUUID\n", uuid);
        return;
    }
    if (!display->getProperty("IOMFBUUID")) {
        display->setProperty("IOMFBUUID", uuid);
        IOLog("oneios-display: IOMFBUUID %s (WindowServer's name of the built-in display; the touch screen's displayUUID)\n", uuid);
    }
}
#else
static void asoft_display_publish_uuid(void) {}
#endif


#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// ---- macOS: a monitor on the phone's USB-C port, as the guest's second display ----------------------------------------------
// xnuhost gives the guest a second virtio-gpu scanout when the display helper reported a monitor (display.c "the second display").
// The guest then has two framebuffers, as a Mac with an external display: a second NativeLegacyDisplay (the panel's class, with its
// own buffer for a console and the CPU's frames) attached to a device-tree node of its own, device_type ext-display-subsystem
// (IOMobileFramebuffer counts such nodes with display-subsystem ones, and names the service that says "external" external-0).
// What a digital display publishes -- the modes (TimingElements), the colour modes (ColorElements), its identity and size
// (DisplayAttributes) and Transport -- is what QuartzCore's update_digital_modes reads; the shape is AppleParavirtDisplay's
// (AppleParavirtGPUIOGPUFamily, createDisplayAttributes), whose VM displays macOS lists as displays.
namespace {
bool putNumber(OSDictionary *dict, const char *key, uint64_t value)
{
    OSNumber *number = OSNumber::withNumber(value, 32);
    const bool ok = number && dict->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
}
bool putBool(OSDictionary *dict, const char *key, bool value) { return dict->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse); }
bool putString(OSDictionary *dict, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    const bool ok = string && dict->setObject(key, string);
    OSSafeReleaseNULL(string);
    return ok;
}
// Puts object under key and gives up the caller's reference (also when it is null: false).
bool putObject(OSDictionary *dict, const char *key, OSObject *object)
{
    const bool ok = object && dict->setObject(key, object);
    OSSafeReleaseNULL(object);
    return ok;
}
OSArray *numbers(const uint32_t *values, unsigned count)
{
    OSArray *array = OSArray::withCapacity(count ? count : 1);
    for (unsigned i = 0; array && i < count; ++i) {
        OSNumber *number = OSNumber::withNumber((uint64_t)values[i], 32);
        const bool ok = number && array->setObject(number);
        OSSafeReleaseNULL(number);
        if (!ok) { OSSafeReleaseNULL(array); }
    }
    return array;
}
// One axis of a timing (IOAVVideoTimingAxisCopy's keys). As AppleParavirtDisplay's own: the blanking is not described (0), the active
// pixels and the rates are.
OSDictionary *axis(uint32_t active, uint32_t preciseRate)
{
    const uint32_t rate = (uint32_t)(((int32_t)preciseRate + 0x8000) & ~0xffff);     // IOAV: the rate rounded to whole Hz, 16.16
    OSDictionary *dict = OSDictionary::withCapacity(9);
    if (dict && putNumber(dict, "Total", 0) && putNumber(dict, "FrontPorch", 0) && putNumber(dict, "SyncWidth", 0) && putNumber(dict, "BackPorch", 0) &&
        putNumber(dict, "Active", active) && putNumber(dict, "SyncRate", rate) && putNumber(dict, "PreciseSyncRate", preciseRate) &&
        putNumber(dict, "SyncPolarity", 0) && putNumber(dict, "PixelRepetition", 0)) return dict;
    OSSafeReleaseNULL(dict);
    return nullptr;
}
OSDictionary *colorElement(uint32_t id, uint32_t depth);
// The colour modes a timing can run in, as QuartzCore reads them: the colour elements themselves, each with the ID it has among
// ColorElements (update_digital_modes reads every entry as a dictionary; an ID alone reads as ID 0 and the timing gets no mode).
OSArray *colorModes(const uint32_t *colors, unsigned count)
{
    OSArray *array = OSArray::withCapacity(count ? count : 1);
    for (unsigned i = 0; array && i < count; ++i) {
        OSDictionary *color = colorElement(colors[i], 8);
        const bool ok = color && array->setObject(color);
        OSSafeReleaseNULL(color);
        if (!ok) { OSSafeReleaseNULL(array); }
    }
    return array;
}
// The monitor's mode as a timing element: the active size at hz, which colour modes it can run in.
OSDictionary *timingElement(unsigned index, uint32_t width, uint32_t height, uint32_t hz, const uint32_t *colors, unsigned colorCount)
{
    const uint32_t vertical = hz << 16;                    // Hz as 16.16
    const uint32_t horizontal = vertical * height;         // lines a second: wraps at 1080 lines and above, as AppleParavirtDisplay's does
    OSDictionary *dict = OSDictionary::withCapacity(24);
    bool ok = dict && putNumber(dict, "ID", 1000 + index) && putNumber(dict, "Score", 1000 - index) && putBool(dict, "IsVirtual", false) &&
              putNumber(dict, "ElementType", 0) && putObject(dict, "ColorModes", colorModes(colors, colorCount)) &&
              putObject(dict, "UnsafeColorElementIDs", numbers(nullptr, 0)) && putObject(dict, "DSCRequiredColorElementIDs", numbers(nullptr, 0)) &&
              putBool(dict, "IsInterlaced", false) && putBool(dict, "IsSplit", false) && putBool(dict, "IsOverscanned", false) &&
              putBool(dict, "IsPreferred", index == 0) && putBool(dict, "IsPromoted", false) && putNumber(dict, "ScanInformation", 0) &&
              putNumber(dict, "StandardType", 0) && putNumber(dict, "TimingType", 0) && putNumber(dict, "TimingStandard", 0) &&
              putNumber(dict, "CEAShortID", 0) && putObject(dict, "HorizontalAttributes", axis(width, horizontal)) &&
              putObject(dict, "VerticalAttributes", axis(height, vertical));
    if (!ok) OSSafeReleaseNULL(dict);
    return dict;
}
// An 8-bit SDR colour mode (AppleParavirtDisplay's element 0: IOAV standard 2, RGB, SDR, colorimetry 0x10).
OSDictionary *colorElement(uint32_t id, uint32_t depth)
{
    OSDictionary *dict = OSDictionary::withCapacity(12);
    bool ok = dict && putNumber(dict, "ID", id) && putNumber(dict, "Score", id) && putBool(dict, "IsVirtual", false) && putNumber(dict, "ElementType", 0) &&
              putNumber(dict, "Depth", depth) && putNumber(dict, "PixelEncoding", 0) && putNumber(dict, "DynamicRange", 0) && putNumber(dict, "EOTF", 0) &&
              putNumber(dict, "Colorimetry", 0x10) && putBool(dict, "SupportsDSC", false) && putNumber(dict, "StandardType", 2);
    if (!ok) OSSafeReleaseNULL(dict);
    return dict;
}
// A point of the colour space, x and y in ten-thousandths: x, y and the gamma as 16.16 (createColorPointDict). No floating point here.
OSDictionary *colorPoint(uint32_t x, uint32_t y)
{
    OSDictionary *dict = OSDictionary::withCapacity(3);
    if (dict && putNumber(dict, "x", ((uint64_t)x * 65536 + 5000) / 10000) && putNumber(dict, "y", ((uint64_t)y * 65536 + 5000) / 10000) &&
        putNumber(dict, "Gamma", 0x10000)) return dict;
    OSSafeReleaseNULL(dict);
    return nullptr;
}
}

// How many monitors the kernel was told of since it started (the touch screen's homing, hid/ASoftwareMacHid.cpp, starts with the first).
extern "C" volatile uint32_t asoft_monitor_publishes;
volatile uint32_t asoft_monitor_publishes = 0;

// NativeLegacyDisplay::publishExternal, at the registration of the monitor's framebuffer.
extern "C" void asoft_external_display_publish(IOService *display, uint32_t width, uint32_t height, uint32_t hz)
{
    asoft_monitor_publishes = asoft_monitor_publishes + 1;
    static const uint32_t colors[1] = {100};
    const uint32_t otherHz = hz == 50 ? 60 : 50;      // the second timing's rate (QuartzCore wants two timings, 10.)
    display->setProperty("external", kOSBooleanTrue);
    char uuid[40] = "44726F69-6456-4D00-0000-000000000002";
    PE_parse_boot_argn("asoft-mac-external-uuid", uuid, sizeof(uuid) - 1);
    if (strlen(uuid) == 36) display->setProperty("IOMFBUUID", uuid);
    // DisplayAttributes: the identity (ProductAttributes), the colour space, the native format and the size of the glass.
    OSDictionary *product = OSDictionary::withCapacity(6);
    OSDictionary *chroma = OSDictionary::withCapacity(3);
    OSDictionary *attributes = OSDictionary::withCapacity(16);
    // an sRGB monitor 23.8 inches across (527 x 296 mm: a 92 dpi 1080p one), as the monitors the helper meets are
    // MaxHorizontalImageSize and MaxVerticalImageSize take centimetres (EDID's unit): 53 x 30, not 527 x 296.
    const uint32_t mmWide = 527, mmHigh = 296;
    bool ok = product && chroma && attributes && putString(product, "ManufacturerID", "APP") && putNumber(product, "ProductID", 0) &&
              putNumber(product, "SerialNumber", 0) && putString(product, "ProductName", "ASoftware Monitor") && putNumber(product, "WeekOfManufacture", 24) &&
              putNumber(product, "YearOfManufacture", 2021) && putObject(chroma, "Red", colorPoint(6400, 3300)) &&
              putObject(chroma, "Green", colorPoint(3000, 6000)) && putObject(chroma, "Blue", colorPoint(1500, 600)) &&
              putBool(attributes, "SupportsPQEOTF", false) && attributes->setObject("ProductAttributes", product) && attributes->setObject("Chromaticity", chroma) &&
              putBool(attributes, "DefaultColorSpaceIsSRGB", true) && putObject(attributes, "DefaultWhitePoint", colorPoint(3127, 3290)) &&
              putBool(attributes, "SupportsStandby", true) && putNumber(attributes, "ContinuousFrequencySupport", 0) &&
              putNumber(attributes, "MaxHorizontalImageSize", (mmWide + 5) / 10) &&
              putNumber(attributes, "MaxVerticalImageSize", (mmHigh + 5) / 10) &&
              putNumber(attributes, "NativeFormatHorizontalPixels", width) && putNumber(attributes, "NativeFormatVerticalPixels", height) &&
              putNumber(attributes, "PreciseAspectRatio", ((uint64_t)width * 65536 + height / 2) / height);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chroma);
    if (ok) display->setProperty("DisplayAttributes", attributes);
    OSSafeReleaseNULL(attributes);
    // Transport, the colour modes and the modes (one: the monitor's, at the rate the helper reported)
    OSDictionary *transport = OSDictionary::withCapacity(2);
    OSArray *colorElements = OSArray::withCapacity(1);
    OSArray *timings = OSArray::withCapacity(2);
    OSDictionary *color = colorElement(100, 8), *timing = timingElement(0, width, height, hz, colors, 1);
    OSDictionary *timing2 = timingElement(1, width, height, otherHz, colors, 1);
    bool listed = transport && colorElements && timings && color && timing && timing2 && putString(transport, "Upstream", "Other") &&
                  putString(transport, "Downstream", "Other") && colorElements->setObject(color) && timings->setObject(timing) &&
                  timings->setObject(timing2);
    if (listed) {
        display->setProperty("Transport", transport);
        display->setProperty("ColorElements", colorElements);
        display->setProperty("TimingElements", timings);
    }
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(colorElements);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(color);
    OSSafeReleaseNULL(timing);
    OSSafeReleaseNULL(timing2);
    IOLog("asoft-display: the monitor's modes: %ux%u at %u Hz (ID 1000, preferred) and at %u Hz (ID 1001)\n", width, height, hz, otherHz);
    IOLog("oneios-display: the monitor's framebuffer publishes external, IOMFBUUID %s, DisplayAttributes %s, %ux%u at %u Hz (modes %s)\n", uuid,
          ok ? "yes" : "NO", width, height, hz, listed ? "yes" : "NO");
}

// The picture of the monitor's buffer until the compositor draws its first frame on it: colour bars over a grey ramp inside a white
// frame (boot argument asoft-external-pattern=0: black). Written through the buffer's own mapping.
static void asoft_external_pattern(IOBufferMemoryDescriptor *buffer, uint32_t width, uint32_t height)
{
    uint32_t *pixels = static_cast<uint32_t *>(buffer->getBytesNoCopy());
    uint32_t pattern = 1;
    PE_parse_boot_argn("asoft-external-pattern", &pattern, sizeof pattern);
    if (!pixels) return;
    if (!pattern) { bzero(pixels, (size_t)width * height * 4); return; }
    static const uint32_t bars[8] = {0xffffffffu, 0xffffff00u, 0xff00ffffu, 0xff00ff00u, 0xffff00ffu, 0xffff0000u, 0xff0000ffu, 0xff000000u};
    const uint32_t border = 6;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t color;
            if (x < border || y < border || x >= width - border || y >= height - border) color = 0xffffffffu;
            else if (y < height * 2 / 3) color = bars[(x * 8) / width];
            else { const uint32_t grey = (x * 255) / width; color = 0xff000000u | grey << 16 | grey << 8 | grey; }
            pixels[(size_t)y * width + x] = color;
        }
}

// After the panel's display runs: the monitor's. Nothing is made without a second scanout (xnuhost's display2=, or the helper's report of
// a monitor), and boot argument asoft-external-display=0 leaves it out.
static void asoft_external_display_create(void)
{
    uint32_t on = 1;
    PE_parse_boot_argn("asoft-external-display", &on, sizeof on);
    uint32_t width = 0, height = 0;
    if (!on || native_legacy_stage != 10 || !droidvm_virtio_display_external(&width, &height)) return;
    if (!width || !height || width > 8192 || height > 8192 || (width & 1) || (height & 1)) {
        IOLog("oneios-display: the monitor's scanout %ux%u is not usable: no second display\n", width, height);
        return;
    }
    const uint32_t hz = 60;
    const uint64_t stride = (uint64_t)width * 4, bytes = (stride * height + 16383) & ~16383ull;
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, ~uint64_t(4095));
    if (!buffer || buffer->prepare() != kIOReturnSuccess) {
        IOLog("oneios-display: no %llu bytes for the monitor's picture: no second display\n", bytes);
        OSSafeReleaseNULL(buffer);
        return;
    }
    const uint64_t base = buffer->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    asoft_external_pattern(buffer, width, height);
    IOService *parent = IOService::getResourceService();
    IODeviceMemory *memory = IODeviceMemory::withRange(base, stride * height);
    OSArray *ranges = OSArray::withCapacity(1);
    IOService *nub = new IOService;
    IOService *display = native_legacy_external_allocate(base, width, height, hz);
    IORegistryEntry *tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    bool nubAttached = false, nubStarted = false, treeAttached = false, attached = false, started = false;
    if (nub && display && memory && ranges && parent && tree && base && nub->init() && display->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebufferMonitor");
        nubAttached = nub->attach(parent);
        nubStarted = nubAttached && nub->start(parent);
        if (nubStarted) {
            const char type[] = "ext-display-subsystem";
            OSData *data = OSData::withBytes(type, sizeof(type));
            if (data && nub->setProperty("device_type", data)) {
                nub->setName("ext-gop-display", gIODTPlane);
                treeAttached = nub->attachToParent(tree, gIODTPlane);
            }
            OSSafeReleaseNULL(data);
            SInt32 score = 0;
            if (treeAttached && display->probe(nub, &score) == display) attached = display->attach(nub);
            if (attached) started = display->start(nub);
        }
    }
    IOLog("oneios-display: the monitor %ux%u (buffer %#llx, %llu bytes): nub %u/%u, tree node %u, display attached %u, started %u\n", width, height,
          base, bytes, nubAttached, nubStarted, treeAttached, attached, started);
    if (started) {
        // The family's power word, as the panel's (oneios_display_power_on): the compositor's swaps are dropped while it is 0.
        uint32_t before = 0, after = 0;
        memcpy(&before, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof before);
        if (!before) display->setPowerState(1, display);
        memcpy(&after, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof after);
        IOLog("oneios-display: the monitor's power word was %u and is %u%s\n", before, after, after ? "" : " (STILL OFF: swaps will be dropped)");
        droidvm_virtio_gpu_external_start(buffer, stride, width, height);
        OSSafeReleaseNULL(tree);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        return;                               // the display, its nub and the buffer stay for the run
    }
    if (started) display->stop(nub);
    if (attached) display->detach(nub);
    if (treeAttached) nub->detachFromParent(tree, gIODTPlane);
    if (nubStarted) nub->stop(parent);
    if (nubAttached) nub->detach(parent);
    OSSafeReleaseNULL(display);
    OSSafeReleaseNULL(nub);
    OSSafeReleaseNULL(tree);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    OSSafeReleaseNULL(buffer);
}
#else
extern "C" void asoft_external_display_publish(IOService *, uint32_t, uint32_t, uint32_t) {}
static void asoft_external_display_create(void) {}
#endif

// Half-float swaps (macOS's WindowServer swaps only 'RGhA' surfaces) go to the virtio scanout as they are and xnuhost converts
// them on the host (virtio_gpu.c), with the GPU-work wait a B8G8R8X8 frame has; NativeLegacyDisplay's own path for them is a
// CPU conversion of every frame into the boot framebuffer inside the swap (WindowServer at 100% of a vCPU in it, about 8 frames
// a second at 1440x3120, macOS 26B131 on the S25, 2026-12-01). Boot argument asoft-half-scanout=0: that CPU conversion.
extern "C" bool asoft_display_half_scanout(void)
{
    uint32_t on = 1;
    PE_parse_boot_argn("asoft-half-scanout", &on, sizeof on);
    return on != 0;
}
// The half-float frames go to blob resources only here (macOS's engine runs the 3D device); the 2D device's half-float resources are
// iOS 27's (below). Not tried on macOS: a macOS run in CPU mode with an engine that says asoft-half-2d=1 could take them.
extern "C" bool asoft_display_half_2d(void)
{
    return false;
}
#endif /* united */
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
// iOS 27 with the reims GPU (asoft-gpu=remote): the render server swaps half-float 'RGhA' surfaces once the Metal device renders
// (960x2080, 8 bytes a pixel, S25 run 8, 2026-12-15), and the engine's virtio-gpu is the 2D device then (no blob resources).
// NativeLegacyDisplay's own path for them converts each frame on the CPU into the boot framebuffer, which the engine takes for the
// console's picture: the guest is never ready (session/ready) and the app's boot screen stays over it. xnuhost says
// asoft-half-2d=1 when its 2D device takes half-float resources and converts them on the host (virtio_gpu.c, remote mode only):
// those frames are then scanned out as they are. Without it (an older engine, or the 3D device, where the frames are what they
// were) nothing changes.
extern "C" bool asoft_display_half_2d(void)
{
    uint32_t on = 0;
    PE_parse_boot_argn("asoft-half-2d", &on, sizeof on);
    return on != 0;
}
extern "C" bool asoft_display_half_scanout(void)
{
    return asoft_display_half_2d();
}
#endif /* united */

static bool displayEnabled()
{
    uint32_t enabled = 1;
    PE_parse_boot_argn("oneios-display", &enabled, sizeof enabled);
    return enabled != 0;
}

// The display's switches: a boot argument wins; an absent one has the value below while the display is on.
boolean_t oneios_display_boot_arg(const char *name, void *value, int size)
{
    if (PE_parse_boot_argn(name, value, size)) return TRUE;
    static const struct { const char *name; uint32_t value; } defaults[] = {
        {"offline-legacy-phase", 4},        // the original framebuffer class published as the system's display
        {"offline-legacy-gop", 1},          // startHardware takes the boot video as the panel
        {"offline-legacy-register", 1},     // registerService
        {"offline-legacy-pm", 1},           // the logical power state the user client's wait needs
        {"offline-legacy-validate", 1},     // swaps are validated (one full-frame BGRA or half-float surface)
        {"offline-legacy-transfer", 1},     // and shown
        {"offline-legacy-cpu-present", 1},  // a frame the virtio scanout did not take is copied and still retires
        {"offline-legacy-unit-scale", 3},   // /chosen display-scale: @3x unless xnuhost says 2
        {"sheng-vsync", 60},                // the refresh tick (work-loop timer) while a client asks for vsync
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
        {"sheng-vsync-min", 24},            // with sheng-vsync-fixed=0 the slowest rate reported (staged/display.rs LEGACY); 24: the family's 1/24 s, ours; upstream 60
        {"sheng-vsync-fixed", 0},           // 1: one fixed 1/hz rate (upstream's default since 83c9f5e7); ours 0 = the 24..hz range of every kit so far, until measured on a phone
        {"sheng-vsync-grid", 0},            // 1: the vsync tick stays on its absolute 1/hz grid after a late fire (staged/display.rs VSYNC); opt-in
#endif /* united */
    };
    if (size != (int)sizeof(uint32_t) || !displayEnabled()) return FALSE;
    for (const auto &entry : defaults) {
        if (strcmp(name, entry.name)) continue;
        memcpy(value, &entry.value, sizeof entry.value);
        return TRUE;
    }
    return FALSE;
}

// OSMetaClass as laid out in libkern/c++/OSMetaClass.h: the vtable pointer, reserved, superClassLink.
struct MetaClassHead { void *vtable; void *reserved; const OSMetaClass *superClassLink; };

static const OSMetaClass *boundParent()
{
    return reinterpret_cast<const OSMetaClass *>(oneios_display_parent_meta_link + vm_kernel_slide);
}

// Before the probe registers NativeLegacyDisplay: is the collection's IOMobileFramebufferLegacy the class the
// bindings were made for?
bool oneios_display_parent_bound(void)
{
    if (!displayEnabled()) {
        oneios_display_stage = 0x41;
        return false;
    }
    const OSSymbol *name = OSSymbol::withCString("IOMobileFramebufferLegacy");
    const OSMetaClass *live = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!live) {
        oneios_display_stage = 0x40;
        IOLog("oneios-display: no IOMobileFramebufferLegacy class (IOMobileGraphicsFamily is not in the kernel collection): no display\n");
        return false;
    }
    if (live != boundParent() || live->getClassSize() != oneios_display_parent_size) {
        oneios_display_stage = 0x81;
        IOLog("oneios-display: the live IOMobileFramebufferLegacy (%p, %u bytes) is not the bound one (%p, %u bytes): the bindings "
              "are for another kernel collection; no display\n", live, live->getClassSize(), boundParent(), oneios_display_parent_size);
        return false;
    }
    oneios_display_stage = 1;
    return true;
}

// After NativeLegacyDisplay's static initializer, before OSMetaClass::postModLoad: the superclass it passed is the
// absolute symbol's value, the link address.
void oneios_display_parent_slide(void)
{
    MetaClassHead *native = reinterpret_cast<MetaClassHead *>(oneios_display_native_meta);
    if (reinterpret_cast<uint64_t>(native->superClassLink) == oneios_display_parent_meta_link) native->superClassLink = boundParent();
}

#if defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: watchos ios16 */
// The stated density, in pixels per inch, for NativeLegacyDisplay's getDotPitch (staged/display.rs DOT_PITCH): true with the
// value stored, false when none was stated (the class then answers as it always did). Plain integer: the family's callers
// take it as is (326 for a 352x430 watch panel) and divide the panel's pixels by it for the size in inches.
bool asoft_display_dot_pitch(uint32_t *pitch)
{
    const uint32_t ppi = asoft_display_ppi;
    if (!ppi || !pitch) return false;
    *pitch = ppi;
    return true;
}

// asoft-display-ppi: stored once at the probe. Out of range (72..1000) is refused and said; absent says nothing.
static void asoft_display_ppi_parse(void)
{
    uint32_t ppi = 0;
    if (!PE_parse_boot_argn("asoft-display-ppi", &ppi, sizeof ppi)) return;
    if (ppi < 72 || ppi > 1000) {
        IOLog("asoft-display: asoft-display-ppi=%u is not 72..1000 pixels per inch: no dot pitch stated\n", ppi);
        return;
    }
    asoft_display_ppi = ppi;
    IOLog("asoft-display: dot pitch %u pixels per inch (asoft-display-ppi)\n", ppi);
}

#endif /* united */
void native_legacy_display_probe(void)
{
#if defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: watchos ios16 */
    asoft_display_ppi_parse();
#endif /* united */
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
    // oneios-complete-on-post (upstream 83c9f5e7): 0 = a swap retires only once the host answered its scanout copy
    // (upstream's default since 2026-11-28: on the S24 Ultra's KMS path the GPU overwrote a surface the host was still
    // copying), 1 = it retires when its scanout and flush are posted (UniXNU-droidvm's default). Ours stays 1, the
    // behaviour of every kernel kit so far: our xnuhost copies the frame itself while it handles the flush, and 0 has
    // not been measured on our phones. oneios-complete-on-post=0 opts in to the wait.
    uint32_t complete_on_post = 1;
    PE_parse_boot_argn("oneios-complete-on-post", &complete_on_post, sizeof complete_on_post);
    droidvm_virtio_complete_on_post = complete_on_post ? 1 : 0;
#endif /* united */
    oneios_native_legacy_display_probe();
    // Stage 3 with init 1: the object exists and waits for the late probe (IOSurface needs bsd_autoconf's IOBSD).
    IOLog("oneios-display: probe: stage %u, class registration %d, object %u bytes (parent %u), init %u\n", native_legacy_stage,
          native_legacy_meta_status, native_legacy_object_size, native_legacy_parent_match, native_legacy_init_result);
}

void native_legacy_display_late_probe(void)
{
    if (!displayEnabled()) return;
    oneios_native_legacy_display_late_probe();
    // Stage 10: IOMobileFramebufferLegacy started on the boot video and registered. 6-8: it did not (which step, below).
    IOLog("oneios-display: late probe: stage %u, IOSurface load %d root %u, tree node %u, probe %u, start %u, scale status %d (/chosen "
          "display-scale %u), power stage %u status %d\n", native_legacy_stage, native_legacy_surface_status, native_legacy_surface_found,
          native_legacy_dt_attached, native_legacy_probe_match, native_legacy_start_result, native_legacy_unit_scale_status,
          native_legacy_chosen_scale, native_legacy_pm_stage, native_legacy_pm_status);
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
    IOLog("oneios-display: panel %ux%u at %#llx (%llu bytes); virtio scanout state %u (2 = presenting), %s resources; complete_on_post=%u (%s)\n",
#endif /* united */
#if defined(ASOFT_SYS_MACOS) /* united: macos */
    IOLog("oneios-display: panel %ux%u at %#llx (%llu bytes); virtio scanout state %u (2 = presenting), %s resources\n",
#endif /* united */
          native_legacy_gop_width, native_legacy_gop_height, native_legacy_gop_physical, native_legacy_gop_bytes,
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
          droidvm_virtio_display_state, droidvm_virtio_display_blob ? "blob" : "2D", droidvm_virtio_complete_on_post,
          droidvm_virtio_complete_on_post ? "retire on post" : "wait for host copy");
#endif /* united */
#if defined(ASOFT_SYS_MACOS) /* united: macos */
          droidvm_virtio_display_state, droidvm_virtio_display_blob ? "blob" : "2D");
    asoft_display_publish_uuid();
#endif /* united */
    oneios_display_power_on();
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_WATCHOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 watchos ios16 */
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */
    asoft_inner_display_create();
#endif /* united */
    // asoft-display-pipe-align (ours, default 0: not published, as in the kits before this one; upstream publishes always). 1: publish.
    uint32_t pipe_align = 0;
    PE_parse_boot_argn("asoft-display-pipe-align", &pipe_align, sizeof pipe_align);
    if (native_legacy_stage == 10 && pipe_align) {
        IOService *display = reinterpret_cast<IOService *>(static_cast<uintptr_t>(native_legacy_object));
        // QuartzCore CA::WindowServer::AppleDisplay::update_display_limits (24B156 0x1844e84a8) reads these two
        // dictionaries from IOMobileFramebuffer to align linear display surfaces. Publishing 64 matches Adreno 750's
        // 64-byte fd6_layout linear pitch alignment and silences backboardd's missing-property warnings.
        if (display) {
            if (OSDictionary *stride = OSDictionary::withCapacity(2)) {
                if (OSNumber *n = OSNumber::withNumber(64ULL, 32)) {
                    stride->setObject("StrideLinearHorizontal", n);
                    stride->setObject("StrideLinearVertical", n);
                    n->release();
                }
                display->setProperty("DisplayPipeStrideRequirements", stride);
                stride->release();
            }
            if (OSDictionary *align = OSDictionary::withCapacity(1)) {
                if (OSNumber *n = OSNumber::withNumber(64ULL, 32)) {
                    align->setObject("PlaneBaseAlignmentLinear", n);
                    n->release();
                }
                display->setProperty("DisplayPipePlaneBaseAlignment", align);
                align->release();
            }
            IOLog("oneios-display: DisplayPipeStrideRequirements and DisplayPipePlaneBaseAlignment published (64)\n");
        }
    }
#endif /* united */
#if defined(ASOFT_SYS_MACOS) /* united: macos */
    asoft_external_display_create();
    // The mirror's scaler (AppleM2ScalerParavirtDriver): only in a record that binds the IOSurface functions it needs.
    if (&asoft_scaler_attach) asoft_scaler_attach();
#endif /* united */
}

// The display is on: said to the family the way the power manager says it.
//
// The family's swap_submit (24A446 v54, 0xfffffe000a18c63c; 24C69 0xfffffe000a213e1c) queues a swap only while the
// display object's power word (the record's display.power: +7180 in 24A446, +8652 in 24C69) is not 0; otherwise it releases the swap and answers success (0xfffffe000a18cfcc), so the compositor sees
// every frame accepted and none is shown. That word is the power state, written by one function only: the family's
// setPowerState (0xfffffe000a1915f4), which the power manager calls. The backend registers two power states and asks
// for state 1 at its start (NativeLegacyDisplay::startDisplay, "logical PM": the panel has no power switch here, it
// is lit by the host), and under this kernel the power manager never made that call: on the PC and on the phone
// `pm stage 2, callbacks 0`, the power word 0, backboardd submitting swap after swap into nothing. (User space cannot do
// it either: the user client's power request, selector 12, answers unsupported in this family unless a platform
// subclass says it manages power.) Why the power manager does not call is not known yet.
//
// So after the start the display is given a moment to be called, and if it was not, setPowerState(1) is called on
// it here: the virtual the power manager would call, with the same arguments; the backend's override passes it
// to the family. Boot argument oneios-display-power=0 leaves this out.
static void oneios_display_power_on(void)
{
    uint32_t wanted = 1;
    PE_parse_boot_argn("oneios-display-power", &wanted, sizeof wanted);
    IOService *display = reinterpret_cast<IOService *>(static_cast<uintptr_t>(native_legacy_object));
    if (!wanted || !display || native_legacy_stage != 10 || native_legacy_pm_stage < 2) return;
    for (unsigned waited = 0; waited < 20 && native_legacy_pm_callbacks == 0; waited++) IOSleep(100);
    const uint32_t called = native_legacy_pm_callbacks;
    uint32_t before = 0, after = 0;
    memcpy(&before, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof before);
    IOReturn status = kIOReturnSuccess;
    if (!called) status = display->setPowerState(1, display);
    memcpy(&after, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof after);
    IOLog("oneios-display: power: %s; the family's power word was %u and is %u%s\n",
          called ? "the power manager called setPowerState" : "the power manager did not call setPowerState in 2 s: called here",
          before, after, after ? "" : " (STILL OFF: swaps will be dropped)");
    (void)status;
}

// The first user clients, swaps and frames go to the log: they are how a boot shows that backboardd found the
// framebuffer and that its frames reach xnuhost's display.
void oneios_display_client_seen(IOReturn status, int pid, uint32_t type, IOUserClient *client)
{
    const uint32_t n = oneios_display_clients;
    oneios_display_clients = n + 1;
    if (n >= 8) return;
    char name[32] = "?";
    proc_name(pid, name, sizeof name);
    IOLog("oneios-display: framebuffer opened by %s[%d], type %u: status %#x, client %s\n", name, pid, type, status,
          client ? client->getMetaClass()->getClassName() : "none");
}

void oneios_display_swap_seen(bool accepted, unsigned reason)
{
    const uint32_t n = oneios_display_swaps[accepted ? 0 : 1];
    oneios_display_swaps[accepted ? 0 : 1] = n + 1;
    // Reasons (NativeLegacyDisplay::validateSwap): 0 a full-frame surface, 5 a blank frame; refused: 1 the display is
    // not ready, 2 not one surface on one layer, 3 not the whole panel, 4 the surface's format or memory.
#if defined(ASOFT_SYS_IOS27) || defined(ASOFT_SYS_MACOS) || defined(ASOFT_SYS_IOS16) /* united: ios27 macos ios16 */
    if (n < 4) IOLog("oneios-display: swap %u %s (reason %u)\n", n + 1, accepted ? "accepted" : "refused", reason);
#endif /* united */
#if defined(ASOFT_SYS_WATCHOS) /* united: watchos */
    if (n < 4 || (n & (n - 1)) == 0) IOLog("oneios-display: swap %u %s (reason %u)\n", n + 1, accepted ? "accepted" : "refused", reason);   // the 1st-4th, then every power of two
#endif /* united */
}
#if defined(ASOFT_SYS_WATCHOS) /* united: watchos */

// ---- 0162: the surface a refused Metal frame had, and 10-bit packed scanout formats
//
// begin asoft-refused
// The validator (NativeLegacyDisplay::validateSwap, reason 4) refuses a surface whose format, size or memory it does not take and says nothing
// (native_legacy_surface_rejected only keeps the numbers in globals). Each distinct set is said once, at most 8: width, height, the format as
// the FourCC and as a number, the plane count, the stride, the allocation size and the length of the memory descriptor.
void oneios_display_surface_refused(uint64_t width, uint64_t height, uint32_t format, uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes)
{
    static struct {
        uint64_t width, height, stride, allocation, bytes;
        uint32_t format, planes;
    } seen[8];
    static unsigned count;
    for (unsigned i = 0; i < count; i++) {
        if (seen[i].width == width && seen[i].height == height && seen[i].stride == stride && seen[i].allocation == allocation &&
            seen[i].bytes == bytes && seen[i].format == format && seen[i].planes == planes) return;
    }
    if (count >= 8) return;
    seen[count].width = width;
    seen[count].height = height;
    seen[count].stride = stride;
    seen[count].allocation = allocation;
    seen[count].bytes = bytes;
    seen[count].format = format;
    seen[count].planes = planes;
    count++;
    char name[5];
    for (unsigned k = 0; k < 4; k++) {
        const uint8_t c = (uint8_t)(format >> (24 - 8 * k));
        name[k] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    name[4] = 0;
    IOLog("oneios-display: refused surface %llux%llu format '%s' (%#x) planes %u stride %llu allocation %llu descriptor %llu bytes (set %u of 8)\n",
          width, height, name, format, planes, stride, allocation, bytes, count);
}
// end asoft-refused

// begin asoft-packed10
// 10-bit packed framebuffers (NativeLegacyDisplay accepts them through staged/display.rs PACKED10): one plane of 32-bit words, R in bits 29..20,
// G in 19..10, B in 9..0, the top two bits alpha or padding. 'l10r' (ARGB2101010) is unsigned normalised: code / 1023. The extended-range forms
// ('w30r' = BGR10_XR, and plane 0 of the two-plane 'b3a8' = RGB10A8_2P_XR10, whose plane 1 holds 8-bit alpha that the opaque scanout leaves
// out) put 0.0 at code 384 and 1.0 at code 894, 1/510 apart: value = (code - 384) / 510, clamped to 0..1, already in the display's encoding.
// The two-plane 'b3a8' (RGB10A8_2P_XR10): IOSurface's stride getter answers the LAST plane's row bytes (the 8-bit alpha plane, 352 rounded to 64 = 384
// on the watch), the colour plane 0 comes first with 4 bytes a pixel on rows of the same 64-byte rounding (352 x 4 = 1408), and the allocation is both
// planes (606208 + 167936 = 774144 for 352x430, each plane rounded to 4096). A plain bounds check on the reported stride refused every such frame
// (stride < width x 4, reason 4). Plane 0's stride is the width x 4 rounded up to 64; the other formats keep the reported stride.
uint64_t oneios_display_plane0_stride(uint32_t format, uint32_t planes, uint64_t reportedStride, uint32_t width)
{
    if (format == 0x62336138 && planes == 2) return ((uint64_t)width * 4 + 63) & ~(uint64_t)63;
    return reportedStride;
}

// Whether the surface's memory holds every row the copy reads: one plane as native_legacy_surface_bounds says it; for b3a8 plane 0's rows
// (plane0 stride x height) plus the alpha plane's rows (reported stride >= width, x height) inside the allocation and the descriptor.
bool oneios_display_surface_fits(uint32_t format, uint32_t planes, uint32_t width, uint32_t height, uint64_t reportedStride,
                                 uint64_t allocation, uint64_t descriptorBytes)
{
    if (!width || !height || width > 16384 || height > 16384) return false;
    if (format == 0x62336138 && planes == 2) {
        const uint64_t s0 = oneios_display_plane0_stride(format, planes, reportedStride, width);
        if (reportedStride < width) return false;
        return allocation >= s0 * height + reportedStride * height && descriptorBytes >= allocation;
    }
    if (reportedStride < (uint64_t)width * 4 || reportedStride > UINT64_MAX / height) return false;
    return allocation >= reportedStride * height && descriptorBytes >= allocation;
}

static uint8_t asoft_xr10_table[1024], asoft_unorm10_table[1024];
static bool asoft_packed10_ready;

static void asoft_packed10_tables(void)
{
    if (asoft_packed10_ready) return;
    for (unsigned code = 0; code < 1024; code++) {
        asoft_xr10_table[code] = code <= 384 ? 0 : code >= 894 ? 255 : (uint8_t)((code - 384 + 1) / 2);
        asoft_unorm10_table[code] = (uint8_t)((code * 255 + 511) / 1023);
    }
    asoft_packed10_ready = true;
}

// Rows of such words to the scanout's BGRA rows (alpha opaque). False when a row runs past either end.
bool oneios_display_convert_packed10(volatile void *dst, uint64_t dstLength, uint64_t dstStride, const void *src, uint64_t srcLength,
                                     uint64_t srcStride, uint32_t width, uint32_t height, uint32_t format)
{
    if (!width || !height || dstStride < (uint64_t)width * 4 || srcStride < (uint64_t)width * 4 ||
        dstStride * (height - 1) + (uint64_t)width * 4 > dstLength || srcStride * (height - 1) + (uint64_t)width * 4 > srcLength) return false;
    asoft_packed10_tables();
    const uint8_t *table = format == 0x6c313072 ? asoft_unorm10_table : asoft_xr10_table;   // 'l10r'
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * y);
        volatile uint32_t *out = reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * y);
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t p = in[x];
            out[x] = 0xff000000u | ((uint32_t)table[(p >> 20) & 0x3ff] << 16) | ((uint32_t)table[(p >> 10) & 0x3ff] << 8) | table[p & 0x3ff];
        }
    }
    return true;
}
// end asoft-packed10
#endif /* united */

void oneios_display_frame_seen(unsigned kind, uint64_t width, uint64_t height)
{
    if (kind > 2) return;
    static const char *const kinds[3] = {"copied to the boot video by the CPU", "blank", "scanned out through virtio-gpu"};
    const uint32_t n = oneios_display_frames[kind];
    oneios_display_frames[kind] = n + 1;
    if (n < 3 || (n & (n - 1)) == 0) {
        if (kind == 2) IOLog("oneios-display: frame %u %s (%llux%llu)\n", n + 1, kinds[kind], width, height);
        else IOLog("oneios-display: frame %u %s\n", n + 1, kinds[kind]);
    }
}

// ---- what Droid-VM's LegacyDisplaySupport27.cpp gives the display
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *, void *, OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *), native_legacy_surface_planes(OSObject *);

// The framebuffer client's default surface (the family's slot 316 leaves it to the backend): BGRA, the panel's size.
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root, uint32_t width, uint32_t height)
{
    if (!root || !width || !height || width > 16384 || height > 16384) return nullptr;
    const uint64_t stride = (uint64_t(width) * 4 + 127) & ~uint64_t(127);
    const uint64_t bytes = (stride * height + 4095) & ~uint64_t(4095);
    OSDictionary *properties = OSDictionary::withCapacity(6);
    if (!properties) return nullptr;
    const char *keys[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow",
                          "IOSurfaceBytesPerElement", "IOSurfacePixelFormat", "IOSurfaceAllocSize"};
    const uint64_t values[] = {width, height, stride, 4, 0x42475241, bytes};
    bool valid = true;
    for (unsigned i = 0; i < 6 && valid; ++i) {
        OSNumber *number = OSNumber::withNumber(values[i], 64);
        valid = number && properties->setObject(keys[i], number);
        if (number) number->release();
    }
    OSObject *surface = valid ? native_legacy_surface_create(root, nullptr, properties) : nullptr;
    properties->release();
    if (!surface) {
        IOLog("oneios-display: the default surface was not created\n");
        return nullptr;
    }
    IOReturn status = native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    valid = status == kIOReturnSuccess && memory && memory->getLength() >= bytes &&
            native_legacy_surface_width(surface) == width && native_legacy_surface_height(surface) == height &&
            native_legacy_surface_stride(surface) == stride && native_legacy_surface_format(surface) == 0x42475241 &&
            native_legacy_surface_planes(surface) == 0;
    IOLog("oneios-display: default surface status %#x valid %u %ux%u stride %llu bytes %llu\n", status, valid, width, height, stride, bytes);
    if (!valid) {
        surface->release();
        return nullptr;
    }
    return surface;
}

// iOS 27's IOSurface has no allocation-size getter: bound the copy by the surface's memory descriptor.
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface)
{
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    return memory ? memory->getLength() : 0;
}

// ---- hooks of other boards. Weak: an archive that has the real thing (the GPU's fences) wins.
extern "C" {
// No boot progress animation: the scanout is always free.
__attribute__((weak)) int boot_progress_prepare_scanout(void) { return 1; }
__attribute__((weak)) void boot_progress_cancel_scanout(void) {}
__attribute__((weak)) void boot_progress_stage(const char *) {}
__attribute__((weak)) int boot_progress_pulse_anchor(uintptr_t, uint64_t, unsigned, unsigned, unsigned) { return 0; }
// No display pipes to hand surfaces to (sheng's direct scanout), and no fence counters of an Adreno driver in this kernel:
// a swap is taken as written, and the virtio scanout waits for the virtio GPU's own submissions.
__attribute__((weak)) volatile uint32_t native_ufs_dpu_state = 0;
__attribute__((weak)) uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
__attribute__((weak)) bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
// No reims kext in this kernel (liboneiosgpu.a's RgfxAcceleratorLocks.cpp has the real one): the display follows no GPU writes
// of the surfaces it is swapped, and takes each swap as written (staged/display.rs GPU_WAIT, iOS 27).
__attribute__((weak)) int asoft_gpu_surface_pending(OSObject *) { return -1; }
// The probes Droid-VM's late probe starts beside the display (key store events, cpufreq, GPU power, touch, HID): not
// this archive's. Compiled into the probe under these names so that the real ones can be linked under their own.
void oneios_display_no_probe(void) {}
}
#if defined(ASOFT_SYS_IOS27) /* united: ios27 */

// ---- asoft-vsync: the vsync tick on the panel's vsync grid (staged/display.rs VSYNC_LOCK; xnuhost asoft-vsync-lock=1).
// The tick (NativeLegacyDisplay's work-loop timer at sheng-vsync=HZ) runs on its own clock, at the phase of the first
// client's registration: against the phone panel's real rate (120.149 Hz on the S25 for a tick of 120.000) the guest's
// frames walk through the refresh, and near surfaceflinger's latch two of them share one refresh or one waits a whole one.
// xnuhost (runtime/xnuhost/src/vsynclock.c) fits the panel's grid from the helper's Choreographer times, steers the
// tick's phase in closed loop on the guest's own hand-offs, and publishes the grid in a page of its own memory: boot
// argument asoft-vsync=0x<address>. A hosted kernel runs in xnuhost's address space, so the page is read where it is
// (as the kernel calls through hosted_vector). xnuhost writes the grid under a sequence count; the kernel writes only
// the k_ fields (its counters, which xnuhost's status line reports). Each tick asks asoft_vsync_tick for the next beat:
//   - on the grid: the first grid point after the tick that ran (and more than half a period after the beat it was due
//     at, so one grid point never gets two beats), armed on a thread call of its own with THREAD_CALL_DELAY_SYS_CRITICAL:
//     IOTimerEventSource::wakeAtTime has SYS_NORMAL urgency, and timer_call_slop gives such a deadline min(delta/8, 1 ms)
//     of coalescing slop, so a 120 Hz beat fires anywhere in its first millisecond; SYS_CRITICAL has none. The call
//     runs the tick gated on the display's work loop, as the timer's action runs, and holds the display while pending.
//   - false (no boot argument, a page that is not one, not locked, stale, torn): the tick's own cadence, as before.
// The layout and the code between BEGIN and END are xnuhost's src/vsynclock.h and src/vsynclock_kernel.h (copied
// unchanged), which its host tests (tests/test_vsynclock.c) run against a simulated tick.
#define XH_VSYNC_MAGIC   0x4c535641u               // "AVSL"
#define XH_VSYNC_VERSION 1u
#define XH_VSYNC_LOCKED  1u
#define XH_VSYNC_LATE_BINS 8
struct xh_vsync_page {
    uint32_t magic, version;                       // 0x00
    uint32_t seq, flags;                           // 0x08
    uint64_t anchor;                               // 0x10 a beat's due time; the beats are anchor + k * period (k >= 0)
    uint64_t period_q32;                           // 0x18 the beat's period in ticks << 32
    uint64_t valid_until;                          // 0x20 no beat on this grid at or after it
    uint64_t gen;                                  // 0x28
    uint64_t host_reserved[2];                     // 0x30
    uint64_t k_ticks;                              // 0x40 beats put on the grid
    uint64_t k_own;                                // 0x48 beats on the own cadence while there is a page
    uint64_t k_last_tick;                          // 0x50 when the last tick ran (mach_absolute_time)
    uint64_t k_last_due;                           // 0x58 the due time of the beat armed on the grid
    uint64_t k_late[XH_VSYNC_LATE_BINS];           // 0x60 grid beats by how late they ran: <50 us, <100, <250, <500, <1 ms, <2, <4, more
    uint64_t k_skipped;                            // 0xa0 grid points passed over
    uint64_t k_version;                            // 0xa8 XH_VSYNC_VERSION once the kernel took the page
    uint64_t kernel_reserved[2];                   // 0xb0
};
static_assert(sizeof(struct xh_vsync_page) == 0xc0, "xnuhost's vsynclock.h");
static_assert(__builtin_offsetof(struct xh_vsync_page, k_ticks) == 0x40, "xnuhost's vsynclock.h");
static_assert(__builtin_offsetof(struct xh_vsync_page, k_late) == 0x60, "xnuhost's vsynclock.h");

// ---- BEGIN asoft-vsync kernel side ----
// The page as it is now, or false (not locked, torn four times in a row, another layout).
static inline bool asoft_vsync_read(const volatile struct xh_vsync_page *p, uint64_t *anchor, uint64_t *period_q32, uint64_t *until)
{
  for (int tries = 0; tries < 4; tries++) {
    const uint32_t s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1) continue;
    const uint32_t flags = p->flags;
    *anchor = p->anchor;
    *period_q32 = p->period_q32;
    *until = p->valid_until;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint32_t s2 = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    if (s1 != s2) continue;
    return p->magic == XH_VSYNC_MAGIC && p->version == XH_VSYNC_VERSION && (flags & XH_VSYNC_LOCKED);
  }
  return false;
}

// The tick that ran at now had been due at due (0: not known). The next tick's due time on the page's grid: the first grid
// point after now that is also more than half a period after due (so that one grid point never gets two ticks), with the
// grid's period in whole ticks for the clients' interval; false: the kernel's own cadence (not locked, stale, odd values).
static inline bool asoft_vsync_next_due(const volatile struct xh_vsync_page *p, uint64_t now, uint64_t due, uint64_t *next, uint64_t *interval)
{
  uint64_t anchor, period, until;
  if (!asoft_vsync_read(p, &anchor, &period, &until)) return false;
  const uint64_t T = (period + (1ull << 31)) >> 32;
  if (T < 1000 || T > (1ull << 28) || now < anchor || now >= until) return false;   // 1000 ticks: 42 us at 24 MHz
  uint64_t from = now + 1;
  if (due && due < now + T && due + T / 2 > from) from = due + T / 2;
  if (from - anchor >= (1ull << 31)) return false;                                     // a grid far in the past: stale
  const uint64_t k = (((from - anchor) << 32) + period - 1) / period;                  // ceil((from - anchor) / T exact)
  const uint64_t at = anchor + ((k * period) >> 32);
  if (at >= until) return false;
  *next = at;
  *interval = T;
  return true;
}

// The bookkeeping of a grid tick that ran late_ns after its due time; skipped: grid points passed over.
static inline void asoft_vsync_count(volatile struct xh_vsync_page *p, uint64_t late_ns, uint64_t skipped)
{
  static const uint64_t edges[XH_VSYNC_LATE_BINS - 1] = { 50000, 100000, 250000, 500000, 1000000, 2000000, 4000000 };
  unsigned bin = 0;
  while (bin < XH_VSYNC_LATE_BINS - 1 && late_ns >= edges[bin]) bin++;
  p->k_late[bin] = p->k_late[bin] + 1;
  if (skipped) p->k_skipped = p->k_skipped + skipped;
}
// ---- END asoft-vsync kernel side ----

// All of the state below is used on the display's work loop only (the tick runs gated, from the timer or the call).
static volatile struct xh_vsync_page *asoftVsyncPage;     // null: no asoft-vsync, or not a page of this layout
static bool asoftVsyncLooked;
// One beat for each display: the panel's (or a foldable's cover's), and a foldable's inner panel's.
static struct asoft_vsync_beat {
    uint64_t due;                                         // the due time of the beat armed on the grid (0: none)
    thread_call_t call;
    IOService *owner;                                     // retained once for the call while it is pending
    IOWorkLoop::Action action;
} asoftVsyncBeats[2];
static uint32_t asoftPanelOf(IOService *display) { return reinterpret_cast<uintptr_t>(display) != static_cast<uintptr_t>(native_legacy_object); }

static volatile struct xh_vsync_page *asoftVsyncTake(void)
{
    if (asoftVsyncLooked) return asoftVsyncPage;
    asoftVsyncLooked = true;
    uint64_t address = 0;
    if (!PE_parse_boot_argn("asoft-vsync", &address, sizeof address) || !address) return nullptr;
    if (address & 7) {
        IOLog("asoft-vsync: 0x%llx is not a page's address: the tick keeps its own cadence\n", (unsigned long long)address);
        return nullptr;
    }
    volatile struct xh_vsync_page *page = reinterpret_cast<volatile struct xh_vsync_page *>(static_cast<uintptr_t>(address));
    if (page->magic != XH_VSYNC_MAGIC || page->version != XH_VSYNC_VERSION) {
        IOLog("asoft-vsync: the page at 0x%llx is not one of version %u (magic 0x%x, version %u): the tick keeps its own cadence\n",
              (unsigned long long)address, XH_VSYNC_VERSION, page->magic, page->version);
        return nullptr;
    }
    page->k_version = XH_VSYNC_VERSION;
    IOLog("asoft-vsync: the display tick follows xnuhost's vsync page at 0x%llx while it is locked\n", (unsigned long long)address);
    asoftVsyncPage = page;
    return page;
}

static void asoftVsyncFire(thread_call_param_t, thread_call_param_t param)
{
    IOService *owner = static_cast<IOService *>(param);
    if (IOWorkLoop *loop = owner->getWorkLoop()) loop->runAction(asoftVsyncBeats[asoftPanelOf(owner)].action, owner);
    owner->release();
}

// The tick that runs at now (due at due) on owner's work loop: true when the next beat is armed on the grid (its due time in
// *next, the grid's period in ticks in *interval; action runs it gated on the work loop), false for the tick's own cadence.
extern "C" bool asoft_vsync_tick(IOService *owner, IOWorkLoop::Action action, uint64_t now, uint64_t due, uint64_t *next, uint64_t *interval)
{
    volatile struct xh_vsync_page *page = asoftVsyncTake();
    if (!page) return false;
    auto &beat = asoftVsyncBeats[asoftPanelOf(owner)];
    const bool onGrid = due && due == beat.due;
    beat.due = 0;
    page->k_last_tick = now;
    uint64_t at = 0, T = 0;
    if (!asoft_vsync_next_due(page, now, due, &at, &T)) {
        page->k_own = page->k_own + 1;
        return false;
    }
    if (!beat.call) beat.call = thread_call_allocate_with_priority(asoftVsyncFire, nullptr, THREAD_CALL_PRIORITY_HIGH);
    if (!beat.call) {
        page->k_own = page->k_own + 1;
        return false;
    }
    if (onGrid && now >= due) {
        uint64_t lateNs = 0;
        absolutetime_to_nanoseconds(now - due, &lateNs);
        const uint64_t steps = (at - due + T / 2) / T;
        asoft_vsync_count(page, lateNs, steps > 1 ? steps - 1 : 0);
    }
    beat.action = action;
    beat.owner = owner;
    owner->retain();
    if (thread_call_enter_delayed_with_leeway(beat.call, owner, at, 0, THREAD_CALL_DELAY_SYS_CRITICAL)) owner->release();   // was pending: it holds one
    beat.due = at;
    page->k_ticks = page->k_ticks + 1;
    page->k_last_due = at;
    *next = at;
    *interval = T;
    return true;
}

// stopVsync (gated): a beat armed on the grid does not run. One already running finds the display's timer gone and ends.
extern "C" void asoft_vsync_stop(IOService *owner)
{
    auto &beat = asoftVsyncBeats[asoftPanelOf(owner)];
    beat.due = 0;
    if (beat.call && beat.owner && thread_call_cancel(beat.call)) beat.owner->release();
}

// ---- asoft-vsync frame info: the render server's display timer on the same grid (staged/display.rs FRAME_INFO).
// The tick above paces the display's vsync clients, but QuartzCore's render server times its frames with a CADisplayTimer
// of its own (QuartzCore 24A446): its period is IOMFBDisplayRefresh's interval and its phase comes only from
// IOMobileFramebuffer's frame-info reports. AccelServer asks selector 74 for the keys (SupportedFrameInfo), opens the
// frame-info queue (notification type 3) and enables the keys it wants (enable_frame_info_tag_list; Presentation_time
// first). For each report frame_info_callback finds the swap's FrameInfo by its swap id and passes Presentation_time
// to add_timing (a time still in the future is dropped as "unexpected presentation time"; the period is averaged over
// up to 256 reports in whole refreshes); timer_callback then re-phases the timer through timing_reference and
// CADisplayTimerAlignPhase. The display offered no key, so the timer kept the phase of its start and the 1/hz period:
// against the panel's real rate the render server's frames walk through the tick's grid.
// With xnuhost's page:
//   - asoft_vsync_refresh: the refresh interval is the page's period while it is locked (else 1/hz, as before);
//   - selector 74 offers Presentation_time with mask 1 (the user client's IOSharedDataQueue at +0x3b8);
//   - slot 214 keeps the keys a client enabled, slot 324 its enable (the node's user client at +0x10) and disable,
//     which the family calls before it releases the queue;
//   - each completed swap gets a presentation time P on the page's grid: the first grid point at or after its
//     retirement, the render server's requested time less an eighth of a period, and half a period after the previous
//     P; never before the requested time itself (the callback's late check is unsigned). Unlocked: the later of the
//     retirement and the requested time. The record {mask 1, swap id, P in continuous time} goes on every enabled
//     client's queue once P has passed (now, or from a thread call armed at P without coalescing slop).
// Also with the page, frame info on or off, each retirement compares the requested time with the grid (the summary's
// "requested ... within 1/8": the render server's phase against the grid, for an A/B with asoft-vsync-frameinfo=0).
// No page (asoft-vsync-lock=0 in xnuhost) or asoft-vsync-frameinfo=0: every entry answers as before.
extern "C" uint64_t mach_continuous_time(void);

#define ASOFT_FI_KEY      "Presentation_time"
#define ASOFT_FI_CLIENTS  8
#define ASOFT_FI_PENDING  16
#define ASOFT_FI_NODE_UC  kFrameInfoNodeClient   // the family's frame-info client node: its user client
#define ASOFT_FI_UC_QUEUE kFrameInfoQueue        // IOMobileFramebufferUserClient: the frame-info IOSharedDataQueue (registerNotificationPort type 3)
#define ASOFT_FI_SAY_NS   10000000000ull

// A report as IOMobileFramebuffer's FrameInfoNotifyFuncIOShq takes it off the queue (PackAndDispatchFrameInfoNotifictionData):
// the keys' mask (low 32 bits; bit i is selector 74's key i), the swap id (low 32 bits), one 64-bit value per key in bit
// order, in the kernel's time base, which the library turns into the render server's (adjust_ni_timestamp).
struct asoft_fi_record { uint64_t mask, swap, presentation; };
struct asoft_fi_client { void *node, *client; uint32_t mask; };

// One for each display (asoftPanelOf): the swap ids and the clients are a display's own.
static struct asoft_fi_state {
    IOLock *lock;
    thread_call_t call;
    uint64_t armed;                                   // the call's deadline while it is pending (0: none)
    struct asoft_fi_client clients[ASOFT_FI_CLIENTS];
    struct { struct asoft_fi_record record; uint64_t at; bool grid; } pending[ASOFT_FI_PENDING];
    unsigned head, count;
    uint64_t last;                                    // the last P given (mach_absolute_time; 0: none)
    uint64_t swaps, reports, onGrid, dropped, refused, noQueue, retiredLate;
    uint64_t near, seen, distanceNs;                  // since the last summary: requested times within 1/8 period of the grid
    int64_t signedNs;                                 // since the last summary: sum of (requested - nearest grid point)
    uint64_t before, after;                           // ... how many were before / after their grid point
    uint64_t bins[8];                                 // ... in eighths of a period from -4/8 to +4/8 around the grid point
    uint64_t raised, raisedNs;                        // P put at the requested time (after its grid point), off the grid; since the last summary
    int64_t shiftTicks;                               // asoft-vsync-fi-shift-us, in ticks (0: P on the page's grid points)
    uint64_t nextSay;
    unsigned changesSaid, clientsSaid;
    bool firstSaid;
} asoftFiPanels[2];

// 0 not looked up; 1 no page; else the page's address, | 2 with asoft-vsync-frameinfo=0. Looked up once (a race looks twice).
static uintptr_t asoftFiState;

static volatile struct xh_vsync_page *asoftFiPage(bool *on)
{
    uintptr_t state = __atomic_load_n(&asoftFiState, __ATOMIC_ACQUIRE);
    if (!state) {
        uint64_t address = 0;
        uint32_t frameInfo = 1;
        PE_parse_boot_argn("asoft-vsync-frameinfo", &frameInfo, sizeof frameInfo);
        state = 1;
        if (PE_parse_boot_argn("asoft-vsync", &address, sizeof address) && address && !(address & 7)) {
            const volatile struct xh_vsync_page *page = reinterpret_cast<volatile struct xh_vsync_page *>(static_cast<uintptr_t>(address));
            if (page->magic == XH_VSYNC_MAGIC && page->version == XH_VSYNC_VERSION) state = static_cast<uintptr_t>(address) | (frameInfo ? 0 : 2);
        }
        int32_t shiftUs = 0;                                       // asoft-vsync-fi-shift-us=N (or -N): P is N us after (before) its grid point
        if (state > 3 && !(state & 2)) PE_parse_boot_argn("asoft-vsync-fi-shift-us", &shiftUs, sizeof shiftUs);
        if (shiftUs > 4000) shiftUs = 4000;
        if (shiftUs < -4000) shiftUs = -4000;
        uintptr_t expected = 0;
        if (__atomic_compare_exchange_n(&asoftFiState, &expected, state, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (shiftUs) {
                uint64_t magnitude = 0;
                nanoseconds_to_absolutetime(static_cast<uint64_t>(shiftUs < 0 ? -shiftUs : shiftUs) * 1000ull, &magnitude);
                asoftFiPanels[0].shiftTicks = asoftFiPanels[1].shiftTicks = shiftUs < 0 ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
                IOLog("asoft-vsync: frame info: reports %d us %s their grid point (asoft-vsync-fi-shift-us)\n", shiftUs < 0 ? -shiftUs : shiftUs, shiftUs < 0 ? "before" : "after");
            }
            if (state & 2) {
                IOLog("asoft-vsync: frame info off (asoft-vsync-frameinfo=0): the render server's timer keeps its own phase and 1/hz\n");
            } else if (state != 1) {
                // The kernel took the page (the tick may never run: no vsync client), so xnuhost's status line does not
                // say "this kernel does not read asoft-vsync".
                reinterpret_cast<volatile struct xh_vsync_page *>(state)->k_version = XH_VSYNC_VERSION;
                IOLog("asoft-vsync: frame info on: the render server gets Presentation_time on xnuhost's vsync grid\n");
            }
        } else {
            state = expected;
        }
    }
    *on = !(state & 2);
    return state == 1 ? nullptr : reinterpret_cast<volatile struct xh_vsync_page *>(state & ~static_cast<uintptr_t>(7));
}

static IOLock *asoftFiLock(asoft_fi_state &asoftFi)
{
    IOLock *lock = __atomic_load_n(&asoftFi.lock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&asoftFi.lock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
    IOLockFree(fresh);
    return expected;
}

// Under the lock. The node's entry, or with add a free one for it; null when the table is full.
static struct asoft_fi_client *asoftFiFind(asoft_fi_state &asoftFi, void *node, bool add)
{
    struct asoft_fi_client *spare = nullptr;
    for (auto &entry : asoftFi.clients) {
        if (entry.node == node) return &entry;
        if (!entry.node && !spare) spare = &entry;
    }
    if (!add || !spare) return nullptr;
    spare->node = node;
    spare->client = nullptr;
    spare->mask = 0;
    return spare;
}

static void asoftFiFire(thread_call_param_t, thread_call_param_t);

// Under the lock: the reports due by now go to every enabled client's queue, oldest first; the call is armed for the next.
static void asoftFiDeliver(asoft_fi_state &asoftFi, volatile struct xh_vsync_page *page, uint64_t now)
{
    while (asoftFi.count) {
        auto &slot = asoftFi.pending[asoftFi.head];
        if (slot.at > now) break;
        for (auto &entry : asoftFi.clients) {
            if (!entry.node || !entry.client) continue;
            OSObject *object = nullptr;
            memcpy(&object, static_cast<const unsigned char *>(entry.client) + ASOFT_FI_UC_QUEUE, sizeof object);
            IOSharedDataQueue *queue = OSDynamicCast(IOSharedDataQueue, object);
            if (!queue) {
                asoftFi.noQueue++;
                continue;
            }
            if (!queue->IOSharedDataQueue::enqueue(&slot.record, sizeof slot.record)) {
                asoftFi.refused++;
                continue;
            }
            asoftFi.reports++;
            if (slot.grid) asoftFi.onGrid++;
            page->kernel_reserved[0] = asoftFi.reports;
            page->kernel_reserved[1] = asoftFi.onGrid;
        }
        asoftFi.head = (asoftFi.head + 1) % ASOFT_FI_PENDING;
        asoftFi.count--;
    }
    if (!asoftFi.count) return;
    const uint64_t at = asoftFi.pending[asoftFi.head].at;
    if (!asoftFi.call) asoftFi.call = thread_call_allocate_with_priority(asoftFiFire, &asoftFi, THREAD_CALL_PRIORITY_HIGH);
    if (!asoftFi.call || asoftFi.armed == at) return;
    thread_call_enter_delayed_with_leeway(asoftFi.call, nullptr, at, 0, THREAD_CALL_DELAY_SYS_CRITICAL);
    asoftFi.armed = at;
}

static void asoftFiFire(thread_call_param_t state, thread_call_param_t)
{
    asoft_fi_state &asoftFi = *static_cast<asoft_fi_state *>(state);
    bool on = false;
    volatile struct xh_vsync_page *page = asoftFiPage(&on);
    IOLock *lock = __atomic_load_n(&asoftFi.lock, __ATOMIC_ACQUIRE);
    if (!page || !lock) return;
    IOLockLock(lock);
    asoftFi.armed = 0;
    asoftFiDeliver(asoftFi, page, mach_absolute_time());
    IOLockUnlock(lock);
}

// collectCompletionReports asks first: is there a page at all (so that, without one, the request is not even read)?
extern "C" bool asoft_frameinfo_wanted(void)
{
    bool on = false;
    return asoftFiPage(&on) != nullptr;
}

// Selector 74: key index of count (one: Presentation_time; mask 1 selects the shared data queue). False: no page.
extern "C" bool asoft_frameinfo_supported(uint32_t index, uint32_t *count, char *key, uint32_t *mask, IOReturn *status)
{
    bool on = false;
    if (!asoftFiPage(&on) || !on) return false;
    *count = 1;
    *mask = 0;
    bzero(key, 64);
    if (index) {
        *status = kIOReturnBadArgument;
        return true;
    }
    strlcpy(key, ASOFT_FI_KEY, 64);
    *mask = 1;
    *status = kIOReturnSuccess;
    static bool said;
    if (!said) {
        said = true;
        IOLog("asoft-vsync: frame info: key %s offered (selector 74)\n", ASOFT_FI_KEY);
    }
    return true;
}

// Slot 214 (selector 73, gated): the keys a client enabled. False: no page.
extern "C" bool asoft_frameinfo_change(uint32_t panel, uint32_t type, void *node, uint32_t mask, IOReturn *status)
{
    bool on = false;
    if (!asoftFiPage(&on) || !on) return false;
    asoft_fi_state &asoftFi = asoftFiPanels[panel ? 1 : 0];
    IOLock *lock = asoftFiLock(asoftFi);
    if (!lock || !node) {
        *status = lock ? kIOReturnBadArgument : kIOReturnNoMemory;
        return true;
    }
    IOLockLock(lock);
    struct asoft_fi_client *entry = asoftFiFind(asoftFi, node, true);
    if (entry) entry->mask = mask;
    const bool say = asoftFi.changesSaid < 4;
    if (say) asoftFi.changesSaid++;
    IOLockUnlock(lock);
    *status = entry ? kIOReturnSuccess : kIOReturnNoResources;
    if (say) IOLog("asoft-vsync: frame info: client %p keys 0x%x (type %u)%s\n", node, mask, type, entry ? "" : ": no room");
    return true;
}

// Slot 324: a frame-info client enabled (its node's user client holds the queue) or disabled. False: no page.
extern "C" bool asoft_frameinfo_client(uint32_t panel, void *node, bool enable)
{
    bool on = false;
    if (!asoftFiPage(&on) || !on) return false;
    asoft_fi_state &asoftFi = asoftFiPanels[panel ? 1 : 0];
    IOLock *lock = asoftFiLock(asoftFi);
    if (!lock || !node) return true;
    void *client = nullptr;
    if (enable) memcpy(&client, static_cast<const unsigned char *>(node) + ASOFT_FI_NODE_UC, sizeof client);
    IOLockLock(lock);
    struct asoft_fi_client *entry = asoftFiFind(asoftFi, node, enable);
    if (entry && enable) entry->client = client;
    if (entry && !enable) *entry = {};
    bool any = false;
    for (const auto &other : asoftFi.clients) any = any || other.node;
    if (!any) {                                       // no one to report to: nothing pending, the call disarmed
        asoftFi.count = 0;
        asoftFi.last = 0;
        if (asoftFi.call && asoftFi.armed) thread_call_cancel(asoftFi.call);
        asoftFi.armed = 0;
    }
    const bool say = asoftFi.clientsSaid < 8;
    if (say) asoftFi.clientsSaid++;
    IOLockUnlock(lock);
    if (say) IOLog("asoft-vsync: frame info: client %p (user client %p) %s%s\n", node, client, enable ? "enabled" : "disabled",
                   enable && !entry ? ": no room" : "");
    return true;
}

// collectCompletionReports: the swap the family completes now, and the time the render server asked for it (the kernel's
// continuous time; 0: none). Its report is put on the clients' queues at P (see above).
extern "C" void asoft_frameinfo_retired(uint32_t panel, uint32_t swap, uint64_t requested)
{
    bool on = false;
    volatile struct xh_vsync_page *page = asoftFiPage(&on);
    if (!page) return;
    asoft_fi_state &asoftFi = asoftFiPanels[panel ? 1 : 0];
    IOLock *lock = asoftFiLock(asoftFi);
    if (!lock) return;
    const uint64_t now = mach_absolute_time();
    const uint64_t continuous = mach_continuous_time();
    const uint64_t offset = continuous > now ? continuous - now : 0;   // the guest's time asleep: continuous - absolute
    uint64_t anchor = 0, period = 0, until = 0;
    const bool locked = asoft_vsync_read(page, &anchor, &period, &until);
    const uint64_t T = locked ? (period + (1ull << 31)) >> 32 : 0;
    bool grid = locked && T >= 1000 && T <= (1ull << 28) && now >= anchor && now < until;
    uint64_t bound = 8 * T;
    if (!grid) nanoseconds_to_absolutetime(100000000ull, &bound);
    uint64_t wanted = requested > offset ? requested - offset : 0;       // mach_absolute_time
    if (wanted > now + bound) wanted = 0;                                // not a time for this swap

    IOLockLock(lock);
    asoftFi.swaps++;
    if (wanted && now > wanted) asoftFi.retiredLate++;
    if (grid && wanted >= anchor && wanted - anchor < (1ull << 31)) {    // the render server's phase against the grid
        const uint64_t k = (((wanted - anchor) << 32) + period / 2) / period;
        const uint64_t point = anchor + ((k * period) >> 32);
        const uint64_t distance = wanted > point ? wanted - point : point - wanted;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(distance, &ns);
        asoftFi.seen++;
        asoftFi.distanceNs += ns;
        if (distance <= T / 8) asoftFi.near++;
        // The same, signed (requested - grid point; negative: the render server asked before the grid point).
        const bool earlier = wanted < point;
        asoftFi.signedNs += earlier ? -static_cast<int64_t>(ns) : static_cast<int64_t>(ns);
        if (earlier) asoftFi.before++; else if (wanted > point) asoftFi.after++;
        const int64_t half = static_cast<int64_t>(T / 2);
        int64_t shifted = (earlier ? -static_cast<int64_t>(distance) : static_cast<int64_t>(distance)) + half;
        int64_t bin = T ? shifted * 8 / static_cast<int64_t>(T) : 0;
        asoftFi.bins[bin < 0 ? 0 : bin > 7 ? 7 : bin]++;
    }
    bool any = false;
    for (const auto &entry : asoftFi.clients) any = any || (entry.node && entry.client);
    bool first = false;
    uint64_t at = 0;
    if (on && any) {
        uint64_t floor = asoftFi.last && asoftFi.last <= now + bound ? asoftFi.last : 0;
        if (grid) {
            uint64_t from = now;
            if (wanted > T / 8 && wanted - T / 8 > from) from = wanted - T / 8;
            if (floor && floor + T / 2 > from) from = floor + T / 2;
            // The grid points are shifted by shiftTicks (0 unless asoft-vsync-fi-shift-us): look for the first one at or after from.
            const int64_t shift = asoftFi.shiftTicks;
            uint64_t base = from;
            if (shift > 0) base = from > static_cast<uint64_t>(shift) ? from - static_cast<uint64_t>(shift) : 0;
            else if (shift < 0) base = from + static_cast<uint64_t>(-shift);
            if (base < anchor) base = anchor;
            if (base - anchor < (1ull << 31)) {
                const uint64_t k = (((base - anchor) << 32) + period - 1) / period;   // ceil, as asoft_vsync_next_due
                at = anchor + ((k * period) >> 32);
                at = shift >= 0 ? at + static_cast<uint64_t>(shift) : at - static_cast<uint64_t>(-shift);
            }
            if (!at || at >= until) grid = false;
            else if (wanted > at) {
                const uint64_t gap = wanted - at;                   // P is not on the grid: it is the render server's own time
                uint64_t gapNs = 0;
                absolutetime_to_nanoseconds(gap, &gapNs);
                asoftFi.raised++;
                asoftFi.raisedNs += gapNs;
                at = wanted;
            }
        }
        if (!grid) {
            at = now;
            if (wanted > at) at = wanted;
            if (floor && floor + 1 > at) at = floor + 1;
        }
        asoftFi.last = at;
        if (asoftFi.count == ASOFT_FI_PENDING) {                         // the oldest is dropped (the render server forgets it)
            asoftFi.head = (asoftFi.head + 1) % ASOFT_FI_PENDING;
            asoftFi.count--;
            asoftFi.dropped++;
        }
        auto &slot = asoftFi.pending[(asoftFi.head + asoftFi.count) % ASOFT_FI_PENDING];
        slot.record = { 1, swap, at + offset };
        slot.at = at;
        slot.grid = grid;
        asoftFi.count++;
        asoftFiDeliver(asoftFi, page, now);
        first = !asoftFi.firstSaid;
        asoftFi.firstSaid = true;
    }
    bool say = false;
    uint64_t swaps = 0, reports = 0, onGrid = 0, dropped = 0, refused = 0, noQueue = 0, late = 0, near = 0, seen = 0, meanNs = 0;
    int64_t signedMeanUs = 0;
    uint64_t before = 0, after = 0, raised = 0, raisedMeanUs = 0, bins[8] = {};
    if (!asoftFi.nextSay) {
        nanoseconds_to_absolutetime(ASOFT_FI_SAY_NS, &asoftFi.nextSay);
        asoftFi.nextSay += now;
    } else if (now >= asoftFi.nextSay) {
        uint64_t step = 0;
        nanoseconds_to_absolutetime(ASOFT_FI_SAY_NS, &step);
        asoftFi.nextSay = now + step;
        say = true;
        swaps = asoftFi.swaps; reports = asoftFi.reports; onGrid = asoftFi.onGrid; dropped = asoftFi.dropped;
        refused = asoftFi.refused; noQueue = asoftFi.noQueue; late = asoftFi.retiredLate;
        near = asoftFi.near; seen = asoftFi.seen; meanNs = seen ? asoftFi.distanceNs / seen : 0;
        signedMeanUs = seen ? asoftFi.signedNs / static_cast<int64_t>(seen) / 1000 : 0;
        before = asoftFi.before; after = asoftFi.after;
        for (unsigned i = 0; i < 8; i++) bins[i] = asoftFi.bins[i];
        raised = asoftFi.raised; raisedMeanUs = raised ? asoftFi.raisedNs / raised / 1000 : 0;
        asoftFi.near = asoftFi.seen = asoftFi.distanceNs = 0;
        asoftFi.signedNs = 0; asoftFi.before = asoftFi.after = 0; asoftFi.raised = asoftFi.raisedNs = 0;
        for (auto &bin : asoftFi.bins) bin = 0;
    }
    IOLockUnlock(lock);
    if (first) {
        IOLog("asoft-vsync: frame info: first report: swap %u at %llu (%s), retired %llu, requested %llu\n", swap,
              (unsigned long long)at, grid ? "on the grid" : "the grid not locked", (unsigned long long)now, (unsigned long long)wanted);
    }
    if (say) {
        IOLog("asoft-vsync: frame info: %llu swaps, %llu reports (%llu on the grid, %llu dropped, %llu refused, %llu without a queue), "
              "%llu retired after the requested time; last 10 s: requested time within 1/8 period of the grid %llu of %llu, mean distance %llu us\n",
              (unsigned long long)swaps, (unsigned long long)reports, (unsigned long long)onGrid, (unsigned long long)dropped,
              (unsigned long long)refused, (unsigned long long)noQueue, (unsigned long long)late, (unsigned long long)near,
              (unsigned long long)seen, (unsigned long long)(meanNs / 1000));
        // Which side: the requested time less its nearest grid point, signed, in eighths of a period from -4/8 to +4/8
        // (a constant lead of the render server shows as one filled bin left of the middle), and the reports that had to be
        // put at the requested time after their grid point (off the grid; the render server's phase then stays where it is).
        IOLog("asoft-vsync: frame info: requested - grid point: mean %lld us, before %llu, after %llu, eighths [%llu %llu %llu %llu | %llu %llu %llu %llu]; "
              "%llu reports at the requested time after the grid point (mean %llu us)\n",
              (long long)signedMeanUs, (unsigned long long)before, (unsigned long long)after,
              (unsigned long long)bins[0], (unsigned long long)bins[1], (unsigned long long)bins[2], (unsigned long long)bins[3],
              (unsigned long long)bins[4], (unsigned long long)bins[5], (unsigned long long)bins[6], (unsigned long long)bins[7],
              (unsigned long long)raised, (unsigned long long)raisedMeanUs);
    }
}

// getRefreshAttributes (the interval in 32.32 seconds and in ticks, for 1/hz): the page's period while it is locked.
extern "C" void asoft_vsync_refresh(uint64_t *interval, uint64_t *machTime)
{
    bool on = false;
    volatile struct xh_vsync_page *page = asoftFiPage(&on);
    if (!page || !on) return;
    static unsigned said;
    const bool say = said < 4;
    if (say) said++;
    uint64_t anchor = 0, period = 0, until = 0, ns = 0;
    if (!asoft_vsync_read(page, &anchor, &period, &until)) {
        if (say) IOLog("asoft-vsync: refresh interval %llu ticks (1/hz): the page is not locked yet\n", (unsigned long long)*machTime);
        return;
    }
    const uint64_t T = (period + (1ull << 31)) >> 32;
    absolutetime_to_nanoseconds(T, &ns);
    if (ns < 4000000 || ns > 42000000) {                               // 1/240 .. 1/24 s
        if (say) IOLog("asoft-vsync: refresh interval %llu ticks (1/hz): the page's %llu ns is out of range\n",
                       (unsigned long long)*machTime, (unsigned long long)ns);
        return;
    }
    if (say) IOLog("asoft-vsync: refresh interval %llu ns (%llu ticks) from the panel's vsync page, for %llu ticks at 1/hz\n",
                   (unsigned long long)ns, (unsigned long long)T, (unsigned long long)*machTime);
    *interval = (ns << 32) / 1000000000ull;
    *machTime = T;
}

// ---- a foldable's inner panel (iPhone Duo): a second framebuffer over virtio-gpu scanout 1 (staged/fold_display.rs).
// xnuhost gives the device tree both panels with product-displays=both: /product/display1 is the inner one. IOMobileFramebuffer
// (24C69) then waits for as many framebuffer services as /arm-io has children of device_type display-subsystem (or
// ext-display-subsystem), and calls the one whose service says primary = 1 and has no `external` an internal display, always
// connected. MobileGestalt's display list, which gives the panel its surface type, is indexed by that same number.
// IOMFBUUID becomes its CADisplay's uniqueId: SpringBoard refuses a second display that has none. The cover keeps what it has.
// Without /product/display1 nothing here is made.
extern "C" IOService *asoft_inner_display_allocate(uint64_t base, uint32_t width, uint32_t height);
extern "C" bool asoft_inner_gpu_mode(uint32_t *width, uint32_t *height);
extern "C" void asoft_inner_gpu_start(IOBufferMemoryDescriptor *buffer, uint32_t width, uint32_t height);

static void asoft_inner_display_create(void)
{
    IORegistryEntry *product = IORegistryEntry::fromPath("/product/display1", gIODTPlane);
    if (!product) return;
    // The panel's own id (/product/display1 framebuffer-identifier), else the iPhone Duo's.
    char uuid[40] = "BF0DC480-5EE2-4EC1-B02B-C75E94759832";
    if (OSData *id = OSDynamicCast(OSData, product->getProperty("framebuffer-identifier")))
        if (id->getLength() >= 36 && id->getLength() <= 37) memcpy(uuid, id->getBytesNoCopy(), 36);
    product->release();
    uint32_t width = 0, height = 0;
    if (native_legacy_stage != 10 || !asoft_inner_gpu_mode(&width, &height) || width > 8192 || height > 8192) {
        IOLog("oneios-display: the inner panel: display stage %u, scanout 1 %ux%u: not made\n", native_legacy_stage, width, height);
        return;
    }
    const uint64_t stride = (uint64_t)width * 4, bytes = (stride * height + 16383) & ~16383ull;
    // The picture shown while the compositor has given none, and the CPU copy's target; swapped surfaces are scanned out themselves.
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, ~uint64_t(16383));
    if (!buffer || buffer->prepare() != kIOReturnSuccess) {
        IOLog("oneios-display: no %llu bytes for the inner panel's picture: not made\n", bytes);
        OSSafeReleaseNULL(buffer);
        return;
    }
    bzero(buffer->getBytesNoCopy(), bytes);
    const uint64_t base = buffer->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    IOService *parent = IOService::getResourceService();
    IODeviceMemory *memory = IODeviceMemory::withRange(base, stride * height);
    OSArray *ranges = OSArray::withCapacity(1);
    IOService *nub = new IOService;
    IOService *display = asoft_inner_display_allocate(base, width, height);
    IORegistryEntry *tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    bool nubAttached = false, nubStarted = false, treeAttached = false, attached = false, started = false;
    asoft_inner_gpu_start(buffer, width, height);
    if (nub && display && memory && ranges && parent && tree && base && nub->init() && display->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("ASoftInnerDisplay");
        // Before the start: the family registers the service in it, and whoever matches it reads these.
        display->setProperty("primary", 1ULL, 32);
        display->setProperty("IOMFBUUID", uuid);
        nubAttached = nub->attach(parent);
        nubStarted = nubAttached && nub->start(parent);
        if (nubStarted) {
            const char type[] = "display-subsystem";
            OSData *data = OSData::withBytes(type, sizeof(type));
            if (data && nub->setProperty("device_type", data)) {
                nub->setName("asoft-inner-display", gIODTPlane);
                treeAttached = nub->attachToParent(tree, gIODTPlane);
            }
            OSSafeReleaseNULL(data);
            SInt32 score = 0;
            if (treeAttached && display->probe(nub, &score) == display) attached = display->attach(nub);
            if (attached) started = display->start(nub);
        }
    }
    IOLog("oneios-display: the inner panel %ux%u (buffer %#llx, %llu bytes, %s): nub %u/%u, tree node %u, display attached %u, started %u\n", width,
          height, base, bytes, uuid, nubAttached, nubStarted, treeAttached, attached, started);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    if (started) {
        // The family's power word, as the cover's (oneios_display_power_on): swaps are dropped while it is 0.
        uint32_t before = 0, after = 0;
        memcpy(&before, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof before);
        if (!before) display->setPowerState(1, display);
        memcpy(&after, reinterpret_cast<const unsigned char *>(display) + kLegacyPowerWord, sizeof after);
        IOLog("oneios-display: the inner panel's power word was %u and is %u%s\n", before, after, after ? "" : " (STILL OFF: swaps will be dropped)");
        OSSafeReleaseNULL(tree);
        return;                               // the display, its nub and the buffer stay for the run
    }
    asoft_inner_gpu_start(nullptr, 0, 0);
    if (attached) display->detach(nub);
    if (treeAttached) nub->detachFromParent(tree, gIODTPlane);
    if (nubStarted) nub->stop(parent);
    if (nubAttached) nub->detach(parent);
    OSSafeReleaseNULL(display);
    OSSafeReleaseNULL(nub);
    OSSafeReleaseNULL(tree);
    OSSafeReleaseNULL(buffer);
}
#endif /* united */
