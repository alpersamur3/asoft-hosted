// SPDX-License-Identifier: MIT
//
// ASoftware: (bootArgSet and makeGpu live in the plug-in's namespace publish, Gpu and streamText outside it) what the visionOS plug-in adds to the iOS one (appended to NativeAdrenoMetalPlugin.mm by userland/metal/vision/build.sh).
//
// 1. Turnip's Darwin backend chooses between two ways to reach the GPU at the start of vkEnumeratePhysicalDevices:
//    the guest's virtio-gpu DRM context (open type 0x4149) or the legacy NativeAdreno connection (open type 0x4147, a
//    KGSL proxy slot). Unless TU_DARWIN_VIRTGPU says, it asks the kernel (GETPARAM DEFAULT_3D), whose answer is the
//    boot argument vgpu-3d=1. The watch's image set (xnuhost.conf boot-args) had no vgpu-3d, so the kernel answered 0, Turnip
//    took the legacy way, this engine has no KGSL proxy slot (IOServiceOpen type 0x4147 -> kIOReturnBusy, e00002d5), and every
//    process ended with "vkEnumeratePhysicalDevices fail" (watchOS, S25, 2026-12-13, kernel k3, engine e382534; the visionOS plug-in keeps the same guard). The iOS 27 hosted runs
//    pass vgpu-3d=1 and open type 0x4149 only. Here the plug-in states the choice itself, so that the visionOS image set does not depend
//    on a boot argument: TU_DARWIN_VIRTGPU=1 unless the process already has it.
// 2. When this is what chose the route, one text line says so ("route forced: no vgpu-3d=1 in boot-args"): a wrong conf stays visible.
// 3. When no device could be made, the one-line log (oneios-gpu-text) names the failing step and its status: the Turnip
//    build's tu_darwin_init_note() ("V caps e00002c2", "L open 4147 e00002d5": V the DRM context, L the legacy way).
#include <mutex>
#include <atomic>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// True where this constructor, and nothing else, chose the route: the process had no TU_DARWIN_VIRTGPU and the kernel's boot
// arguments have no vgpu-3d=1, so without it Turnip would have taken the legacy connection. It hides a wrong image set conf, so
// the plug-in says it once, on the text line (visionRouteNote), where the device is made.
static bool gVisionRouteForced, gVisionRouteTold;

__attribute__((constructor)) static void visionVirtgpuDefault() {
    if (!getenv("TU_DARWIN_VIRTGPU") && !publish::bootArgSet("vgpu-3d=1")) gVisionRouteForced = true;
    setenv("TU_DARWIN_VIRTGPU", "1", 0);
}

// kit 56: the plug-in's own diagnostic rows (boot timing, shader cache, memory and pool rows, the cache directory) follow the census
// switch of SharedTexture.inc: asoft-census=1 in boot-args or in the switches file, or census-on beside it. Default off.
#ifndef VISION_SWITCH_DIR
#define VISION_SWITCH_DIR "/private/var/ngpu/debug/"
#endif
static bool visionWordIn(const char *text, const char *word) {
    const size_t length = strlen(word);
    for (const char *at = strstr(text, word); at; at = strstr(at + 1, word)) {
        const char end = at[length];
        if ((at == text || at[-1] == ' ' || at[-1] == '\n' || at[-1] == '\t' || at[-1] == '\r') && (!end || end == ' ' || end == '\n' || end == '\t' || end == '\r')) return true;
    }
    return false;
}
static bool visionCensusRead() {
    if (publish::bootArgSet("asoft-census=1") || access(VISION_SWITCH_DIR "census-on", F_OK) == 0) return true;
    char text[2048];
    FILE *file = fopen(VISION_SWITCH_DIR "switches", "r");
    if (!file) return false;
    text[fread(text, 1, sizeof text - 1, file)] = 0;
    fclose(file);
    return visionWordIn(text, "asoft-census=1");
}
static bool visionCensusRows() {
    static const bool on = visionCensusRead();
    return on;
}

// kit 19: backboardd (the render server) never got the problem hook (only clients do), so its NBLOG rows reached nobody. Here it gets one
// that forwards the vision rows only (wk, stx, sh, bk, st B, rp/px of its passes), at most 500 of them.
static void visionBackboarddHook(const char *problem) {
    static std::atomic<int> sent{0};
    static const char *const keep[] = {"native-metal: wk ", "native-metal: stx ", "native-metal: sh ", "native-metal: bk", "native-metal: st B",
                                       "native-metal: rp", "native-metal: px", "native-metal: tos ", "native-metal: rpb ",
                                       "native-metal: cen", "native-metal: st C", "missing ", "native-metal: pf", "native-metal: mip", "native-metal: dk", "native-metal: sel", "native-metal: fam", "native-metal: pr", "native-metal: cap", "native-metal: icb", "native-metal: st D", "native-metal: cq", "native-metal: fr", "native-metal: dv", "native-metal: exc", "native-metal: fp", "native-metal: tile", "native-metal: tp", "native-metal: cmp", "native-metal: ew", "native-metal: amp", "native-metal: ps", "native-metal: dz", "native-metal: dcl", "native-metal: fx", "native-metal: bp", "native-metal: bd", "native-metal: bg", "native-metal: bm", "native-metal: bs", "native-metal: bc", "native-metal: bz", "native-metal: fmt", "native-metal: mist", "native-metal: pnull", "native-metal: ck", "native-metal: cskip", "native-metal: vkf", "native-metal: ctx", "native-metal: pnd", "native-metal: shx", "native-metal: shp", "native-metal: hmd ", "native-metal: occ", "native-metal: ark ", "native-metal: ico", "native-metal: kit ", "native-metal: bt ", "native-metal: pn why ", "native-metal: Fb", "native-metal: rf"};
    bool wanted = false;
    for (const char *prefix : keep) if (!strncmp(problem, prefix, strlen(prefix))) wanted = true;
    // kit 48: the pipeline rows (pnull, ck, cskip, vkf) have a count of their own, 1500, so a full 2500 never hides a new pipeline's name.
    // kit 53: and so have the null pipelines' names (pnull: 64 of them, 11 rows each), the share rows (shx, shp) and the head pose (hmd):
    // none of them uses up another's count.
    static std::atomic<int> sentPriority{0}, sentNull{0}, sentShare{0}, sentPose{0};
    // kit 55: and so have the culling switch (occl) and the occ, ark and ico rows.
    static std::atomic<int> sentOccl{0}, sentOcc{0}, sentArk{0}, sentIco{0};
    // kit 60: and so have the imageblock's rows (bt) and the refused pipelines' reasons (pn why).
    static std::atomic<int> sentBt{0};
    static std::atomic<int> sentRefuse{0};   // why a command buffer was refused (Refusal.inc)
    static const char *const priority[] = {"native-metal: ck", "native-metal: cskip", "native-metal: vkf", "native-metal: ctx", "native-metal: pnd"};
    bool urgent = false;
    for (const char *prefix : priority) if (!strncmp(problem, prefix, strlen(prefix))) urgent = true;
    // The frame trace's rows (FrameTrace.inc) have their own count. What is dropped here is counted by its first word and said beside
    // every totals row of the trace ("Fb0D n<all> <word>:<count> ..."), so that a row that never arrives can be told from one never made.
    static std::atomic<int> sentTrace{0};
    static std::mutex dropLock;
    static char word[6][12];
    static int count[6], dropped;
    if (!wanted) {
        std::lock_guard<std::mutex> g(dropLock);
        dropped++;
        const char *text = strncmp(problem, "native-metal: ", 14) ? problem : problem + 14;
        const size_t length = strcspn(text, " :");
        char first[12];
        snprintf(first, sizeof first, "%.*s", (int)(length < 9 ? length : 9), text);
        for (int i = 0; i < 6; i++) {
            if (!word[i][0]) snprintf(word[i], sizeof word[i], "%s", first);
            if (!strcmp(word[i], first)) { count[i]++; break; }
        }
        return;
    }
    if (!strncmp(problem, "native-metal: Fb0S", 18)) {
        char row[64] = "";
        {
            std::lock_guard<std::mutex> g(dropLock);
            if (dropped) {
                int at = snprintf(row, sizeof row, "native-metal: Fb0D n%d", dropped);
                for (int i = 0; i < 6 && word[i][0] && at < 52; i++) at += snprintf(row + at, sizeof row - at, " %s:%d", word[i], count[i]);
            }
        }
        if (row[0]) publish::clientFailure(publish::gClientPort, "problem", row);
    }
    if (!strncmp(problem, "native-metal: Fb", 16)) {
        if (sentTrace.fetch_add(1) >= 900) return;
    } else if (!strncmp(problem, "native-metal: rf", 16)) {
        if (sentRefuse.fetch_add(1) >= 600) return;
    } else if (!strncmp(problem, "native-metal: bt ", 17) || !strncmp(problem, "native-metal: pn why ", 21)) {
        if (sentBt.fetch_add(1) >= 200) return;
    } else if (!strncmp(problem, "native-metal: pnull", 19)) {
        if (sentNull.fetch_add(1) >= 1000) return;
    } else if (!strncmp(problem, "native-metal: shx", 17) || !strncmp(problem, "native-metal: shp", 17)) {
        if (sentShare.fetch_add(1) >= 1000) return;
    } else if (!strncmp(problem, "native-metal: occl ", 19)) {
        if (sentOccl.fetch_add(1) >= 100) return;
    } else if (!strncmp(problem, "native-metal: occ ", 18)) {
        if (sentOcc.fetch_add(1) >= 1500) return;
    } else if (!strncmp(problem, "native-metal: ark ", 18)) {
        if (sentArk.fetch_add(1) >= 1500) return;
    } else if (!strncmp(problem, "native-metal: ico", 17)) {
        if (sentIco.fetch_add(1) >= 2500) return;
    } else if (!strncmp(problem, "native-metal: hmd ", 18)) {
        if (sentPose.fetch_add(1) >= 1500) return;
    } else if (urgent) {
        if (sentPriority.fetch_add(1) >= 1500) return;
    } else if (sent.fetch_add(1) >= 2500) return;
    publish::clientFailure(publish::gClientPort, "problem", problem);
}

static void visionRouteNote(unsigned port) {
    if (!strcmp(getprogname(), "backboardd") || !strcmp(getprogname(), "RealityLauncher")) {
        publish::gClientPort = port;
        native_bridge_metal_problem_hook = visionBackboarddHook;
    }
    if (!gVisionRouteForced || gVisionRouteTold) return;
    gVisionRouteTold = true;
    if (Gpu *gpu = publish::makeGpu(port)) {
        streamText(*gpu, "route forced: no vgpu-3d=1 in boot-args");
        delete gpu;
    }
}

static const char *visionTurnipNote() {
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
