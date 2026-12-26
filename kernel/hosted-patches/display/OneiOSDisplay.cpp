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
//   - the panel's density (asoft-display-ppi=N, 72..1000 pixels per inch; xnuhost's --set ppi=N). The family answers the
//     framebuffer's dot pitch (IOMobileFramebufferGetDotPitch, and the physical size) through the virtual getDotPitch
//     (slot 190), which NativeLegacyDisplay overrides: it reads a `dot-pitch` property of its provider, and the provider
//     here is a plain nub made at runtime that has none (kIOReturnNotFound). Without a dot pitch MobileGestalt has no main
//     screen class (watchOS: "Screen class invalid", ClockFace aborts). native_legacy_display_probe stores the stated value
//     and staged/display.rs DOT_PITCH makes the override answer it first; absent, nothing changes (0131).
//   - what Droid-VM's generated support file gives the display (the default surface, the surface's allocation
//     size) and the hooks of boards this guest is not (boot progress, the DPU window, Adreno's fences).
//
// The surface factory and allocation are Droid-VM's LegacyDisplaySupport27.cpp (build-droidvm-legacy-display.py,
// BSD-2-Clause-Patent).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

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
extern volatile uint32_t droidvm_virtio_complete_on_post;

// 0 not started; 1 the parent class is the bound one; 0x40 no such class (no kernel collection); 0x41 turned off;
// 0x81 the live class is not the bound one. For a debugger and the log.
volatile uint32_t oneios_display_stage;
// Framebuffer user clients opened, swaps accepted and refused, frames by kind (0 CPU copy, 1 blank, 2 virtio scanout).
volatile uint32_t oneios_display_clients, oneios_display_swaps[2], oneios_display_frames[3];
// The panel's density in pixels per inch as the host stated it (asoft-display-ppi), 0 = not stated.
volatile uint32_t asoft_display_ppi;

void native_legacy_display_probe(void);
void native_legacy_display_late_probe(void);
bool asoft_display_dot_pitch(uint32_t *pitch);
boolean_t oneios_display_boot_arg(const char *name, void *value, int size);
bool oneios_display_parent_bound(void);
void oneios_display_parent_slide(void);
void oneios_display_client_seen(IOReturn status, int pid, uint32_t type, IOUserClient *client);
void oneios_display_frame_seen(unsigned kind, uint64_t width, uint64_t height);
void oneios_display_swap_seen(bool accepted, unsigned reason);
void oneios_display_surface_refused(uint64_t width, uint64_t height, uint32_t format, uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes);
bool oneios_display_convert_packed10(volatile void *dst, uint64_t dstLength, uint64_t dstStride, const void *src, uint64_t srcLength,
                                     uint64_t srcStride, uint32_t width, uint32_t height, uint32_t format);
uint64_t oneios_display_plane0_stride(uint32_t format, uint32_t planes, uint64_t reportedStride, uint32_t width);
bool oneios_display_surface_fits(uint32_t format, uint32_t planes, uint32_t width, uint32_t height, uint64_t reportedStride,
                                 uint64_t allocation, uint64_t descriptorBytes);
}

static void oneios_display_power_on(void);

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
        {"sheng-vsync-min", 24},            // with sheng-vsync-fixed=0 the slowest rate reported (staged/display.rs LEGACY); 24: the family's 1/24 s, ours; upstream 60
        {"sheng-vsync-fixed", 0},           // 1: one fixed 1/hz rate (upstream's default since 83c9f5e7); ours 0 = the 24..hz range of every kit so far, until measured on a phone
        {"sheng-vsync-grid", 0},            // 1: the vsync tick stays on its absolute 1/hz grid after a late fire (staged/display.rs VSYNC); opt-in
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

void native_legacy_display_probe(void)
{
    asoft_display_ppi_parse();
    // oneios-complete-on-post (upstream 83c9f5e7): 0 = a swap retires only once the host answered its scanout copy
    // (upstream's default since 2026-11-28: on the S24 Ultra's KMS path the GPU overwrote a surface the host was still
    // copying), 1 = it retires when its scanout and flush are posted (UniXNU-droidvm's default). Ours stays 1, the
    // behaviour of every kernel kit so far: our xnuhost copies the frame itself while it handles the flush, and 0 has
    // not been measured on our phones. oneios-complete-on-post=0 opts in to the wait.
    uint32_t complete_on_post = 1;
    PE_parse_boot_argn("oneios-complete-on-post", &complete_on_post, sizeof complete_on_post);
    droidvm_virtio_complete_on_post = complete_on_post ? 1 : 0;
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
    IOLog("oneios-display: panel %ux%u at %#llx (%llu bytes); virtio scanout state %u (2 = presenting), %s resources; complete_on_post=%u (%s)\n",
          native_legacy_gop_width, native_legacy_gop_height, native_legacy_gop_physical, native_legacy_gop_bytes,
          droidvm_virtio_display_state, droidvm_virtio_display_blob ? "blob" : "2D", droidvm_virtio_complete_on_post,
          droidvm_virtio_complete_on_post ? "retire on post" : "wait for host copy");
    oneios_display_power_on();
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
}

// The display is on: said to the family the way the power manager says it.
//
// The family's swap_submit (24A446 v54, 0xfffffe000a18c63c) queues a swap only while the display object's word at
// +7180 is not 0; otherwise it releases the swap and answers success (0xfffffe000a18cfcc), so the compositor sees
// every frame accepted and none is shown. That word is the power state, written by one function only: the family's
// setPowerState (0xfffffe000a1915f4), which the power manager calls. The backend registers two power states and asks
// for state 1 at its start (NativeLegacyDisplay::startDisplay, "logical PM": the panel has no power switch here, it
// is lit by the host), and under this kernel the power manager never made that call: on the PC and on the phone
// `pm stage 2, callbacks 0`, +7180 = 0, backboardd submitting swap after swap into nothing. (User space cannot do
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
    memcpy(&before, reinterpret_cast<const unsigned char *>(display) + 7180, sizeof before);
    IOReturn status = kIOReturnSuccess;
    if (!called) status = display->setPowerState(1, display);
    memcpy(&after, reinterpret_cast<const unsigned char *>(display) + 7180, sizeof after);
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

static void asoft_display_ready_once(unsigned from);   // 0164, below

void oneios_display_swap_seen(bool accepted, unsigned reason)
{
    if (accepted && reason == 0) asoft_display_ready_once(2);
    const uint32_t n = oneios_display_swaps[accepted ? 0 : 1];
    oneios_display_swaps[accepted ? 0 : 1] = n + 1;
    // Reasons (NativeLegacyDisplay::validateSwap): 0 a full-frame surface, 5 a blank frame; refused: 1 the display is
    // not ready, 2 not one surface on one layer, 3 not the whole panel, 4 the surface's format or memory.
    if (n < 4 || (n & (n - 1)) == 0) IOLog("oneios-display: swap %u %s (reason %u)\n", n + 1, accepted ? "accepted" : "refused", reason);   // the 1st-4th, then every power of two
}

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

// begin asoft-ready
// 0164 (ours): asoft-display-ready=1 tells xnuhost "the guest is ready" (the host call the vector's `ready` entry is, which writes
// session/ready and lifts the app's cover) at the first frame the CPU copied into the boot video (kind 0 of oneios_display_frame_seen:
// a swap the display accepted whose pixels the 10-bit path, or the BGRA CPU path, put in the boot framebuffer). xnuhost's own
// readiness test skips every scanout of the boot framebuffer (virtio_gpu.c frame_shown: on iOS 27 that is the kernel console), so a guest
// whose compositor frames all reach the scanout through that buffer (the watch's Metal frames, converted from 10 bit by the CPU) never
// became ready. Off by default: no iOS 27, macOS or iOS 16 kernel is changed unless the argument is given, and the host call is
// idempotent (xh_guest_ready exchanges a flag), so a second system's own first frame does not matter.
extern "C" {
extern const uint64_t *hosted_vector;        // struct xh_vector *: [0] abi + size, [1] info, [2] console_write, [3] halt, [4] ready
extern int64_t hosted_hc(uintptr_t fn, void *cpu, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
extern void hosted_irq_poll(void);
}

static void asoft_display_ready_call(void)
{
    // The host call is made masked, on the vCPU block x18 names (hosted.h: hosted_irq_mask, hosted_cpu, hosted_irq_unmask).
    uint32_t old, one;
    void *cpu;
    __asm__ volatile ("ldr %w0, [x18, #4]\n\tmov %w1, #1\n\tstr %w1, [x18, #4]\n\tmov %2, x18" : "=&r"(old), "=&r"(one), "=r"(cpu) : : "memory");
    (void)hosted_hc((uintptr_t)hosted_vector[4], cpu, 0, 0, 0, 0, 0);
    if (!old) {
        uint32_t pending;
        __asm__ volatile ("str wzr, [x18, #4]\n\tldr %w0, [x18, #8]" : "=&r"(pending) : : "memory");
        if (__builtin_expect(pending != 0, 0)) hosted_irq_poll();
    }
}

// from: 1 a frame the CPU copied to the boot video (oneios_display_frame_seen kind 0), 2 an accepted swap of a full-frame surface
// (oneios_display_swap_seen). asoft-display-ready=1 acts on the first, =2 on the second (a test of the host call on a kernel whose frames
// all go through virtio-gpu: the PC's 2D runs), anything else (0, absent) on neither.
static void asoft_display_ready_once(unsigned from)
{
    static uint32_t state;                    // 0 argument not read, 1 off, 2 on and not yet told, 3 told
    static uint32_t mode;
    uint32_t s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (s == 0) {
        uint32_t wanted = 0;
        PE_parse_boot_argn("asoft-display-ready", &wanted, sizeof wanted);
        mode = wanted;
        s = (wanted == 1 || wanted == 2) ? 2 : 1;
        __atomic_store_n(&state, s, __ATOMIC_RELEASE);
    }
    if (s != 2 || mode != from || !__atomic_compare_exchange_n(&state, &s, 3, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (!hosted_vector) return;
    IOLog("oneios-display: the guest is ready (asoft-display-ready=%u: %s)\n", mode, from == 1 ? "the first frame the CPU copied to the boot video" : "the first accepted swap");
    asoft_display_ready_call();
}
// end asoft-ready

void oneios_display_frame_seen(unsigned kind, uint64_t width, uint64_t height)
{
    if (kind > 2) return;
    if (kind == 0) asoft_display_ready_once(1);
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
// The probes Droid-VM's late probe starts beside the display (key store events, cpufreq, GPU power, touch, HID): not
// this archive's. Compiled into the probe under these names so that the real ones can be linked under their own.
void oneios_display_no_probe(void) {}
}
