// SPDX-License-Identifier: MIT
//
// ASoftware: (bootArgSet and makeGpu live in the plug-in's namespace publish, Gpu and streamText outside it) what the watch plug-in adds to the iOS one (appended to NativeAdrenoMetalPlugin.mm by userland/metal/watch/build.sh).
//
// 1. Turnip's Darwin backend chooses between two ways to reach the GPU at the start of vkEnumeratePhysicalDevices:
//    the guest's virtio-gpu DRM context (open type 0x4149) or the legacy NativeAdreno connection (open type 0x4147, a
//    KGSL proxy slot). Unless TU_DARWIN_VIRTGPU says, it asks the kernel (GETPARAM DEFAULT_3D), whose answer is the
//    boot argument vgpu-3d=1. The watch's image set (xnuhost.conf boot-args) has no vgpu-3d, so the kernel answered 0, Turnip
//    took the legacy way, this engine has no KGSL proxy slot (IOServiceOpen type 0x4147 -> kIOReturnBusy, e00002d5), and every
//    process ended with "vkEnumeratePhysicalDevices fail" (S25, 2026-12-13, kernel k3, engine e382534). The iOS 27 hosted runs
//    pass vgpu-3d=1 and open type 0x4149 only. Here the plug-in states the choice itself, so that the watch does not depend
//    on a boot argument: TU_DARWIN_VIRTGPU=1 unless the process already has it.
// 2. When this is what chose the route, one text line says so ("route forced: no vgpu-3d=1 in boot-args"): a wrong conf stays visible.
// 3. When no device could be made, the one-line log (oneios-gpu-text) names the failing step and its status: the Turnip
//    build's tu_darwin_init_note() ("V caps e00002c2", "L open 4147 e00002d5": V the DRM context, L the legacy way).
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

// True where this constructor, and nothing else, chose the route: the process had no TU_DARWIN_VIRTGPU and the kernel's boot
// arguments have no vgpu-3d=1, so without it Turnip would have taken the legacy connection. It hides a wrong image set conf, so
// the plug-in says it once, on the text line (watchRouteNote), where the device is made.
static bool gWatchRouteForced, gWatchRouteTold;

__attribute__((constructor)) static void watchVirtgpuDefault() {
    if (!getenv("TU_DARWIN_VIRTGPU") && !publish::bootArgSet("vgpu-3d=1")) gWatchRouteForced = true;
    setenv("TU_DARWIN_VIRTGPU", "1", 0);
}

static void watchRouteNote(unsigned port) {
    if (!gWatchRouteForced || gWatchRouteTold) return;
    gWatchRouteTold = true;
    if (Gpu *gpu = publish::makeGpu(port)) {
        streamText(*gpu, "route forced: no vgpu-3d=1 in boot-args");
        delete gpu;
    }
}

static const char *watchTurnipNote() {
    typedef const char *(*NoteFn)(void);
    static char note[48];
    NoteFn fn = reinterpret_cast<NoteFn>(dlsym(RTLD_DEFAULT, "tu_darwin_init_note"));
    if (!fn) {
        char path[1024];
        if (turnip::libraryPath(path, sizeof path))
            if (void *image = dlopen(path, RTLD_LAZY | RTLD_NOLOAD)) fn = reinterpret_cast<NoteFn>(dlsym(image, "tu_darwin_init_note"));
    }
    const char *text = fn ? fn() : nullptr;
    strlcpy(note, text && *text ? text : "no note", sizeof note);
    return note;
}
