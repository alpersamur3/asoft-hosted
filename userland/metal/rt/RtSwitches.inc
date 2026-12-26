// OneiOS: the switches of the bridge on metal2vulkan-rt (userland/metal/rt, docs/switches.md), read once as the plug-in
// loads, before any device is made. Appended to the staged NativeAdrenoMetalPlugin.mm by userland/metal/build.sh `stage`
// with METAL_RUNTIME=rt only (the 624bab3 build has none of these).
//   boot-args-add=oneios-blur-render-pass=1  A/B: use QuartzCore render-pass blur in backboardd only.
//   boot-args-add=oneios-dont-care=1      Metal's DontCare stores as DONT_CARE (rt 0005 on, an A/B of the speed only: it
//                                         loses the draws before a split pass's split; the bridge reads
//                                         METAL2VULKAN_DONT_CARE_STORES=1). Without it they store, the default.
//   boot-args-add=oneios-queue-priority=0 no global queue priority (rt 0006 off; the plug-in's variable is
//                                         METAL2VULKAN_QUEUE_PRIORITY=default, which the bridge takes as none)
//   boot-args-add=oneios-sysmem=1         force Turnip system-memory rendering (TU_DEBUG=sysmem,nocb) as an A/B;
//                                         the default on 8-bit BGRA displays is TU_DEBUG=nocb (Turnip's autotuner
//                                         choosing GMEM or sysmem per pass with turnip-gmem-mutable-swap.patch,
//                                         avoiding sysmem's stale runs and garbled composited layers on Adreno 750;
//                                         sheng-tu-debug= still overrides).
//   boot-args-add=oneios-bb-block-mib=N   opt-in backboardd METAL2VULKAN_BLOCK_MIB (clamped 1..=64; unset by default;
//                                         /private/var/ngpu/debug/block-mib still wins).
//   boot-args-add=oneios-bb-reserve-ms=N  opt-in backboardd METAL2VULKAN_FREE_RESERVE_MS (>0; unset by default).
//   boot-args-add=oneios-bb-idle-ms=N     opt-in backboardd METAL2VULKAN_IDLE_MS (clamped 50..=60000; default 2000).
//   boot-args-add=oneios-bb-idle-max-mib=N opt-in backboardd METAL2VULKAN_IDLE_MAX_MIB (0..=2048; default 96).
//   boot-args-add=oneios-bb-bo-cache-mb=N opt-in backboardd TU_DARWIN_BO_CACHE_MB (clamped 4..=128; small budget
//                                         clamp(N/6, 2..=16); default 48/12 when unset).
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <os/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace oneios_rt {

// Whether the kernel's boot-args hold `word` as a whole word.
static bool bootWord(const char *args, const char *word) {
    const size_t length = strlen(word);
    for (const char *at = strstr(args, word); at; at = strstr(at + 1, word)) {
        const char end = at[length];
        if ((at == args || at[-1] == ' ') && (end == 0 || end == ' ')) return true;
    }
    return false;
}

// Parses an unsigned decimal integer from a whole boot-arg word `<key><N>`.
static bool bootUInt(const char *args, const char *key, unsigned long *out) {
    const size_t length = strlen(key);
    for (const char *at = strstr(args, key); at; at = strstr(at + 1, key)) {
        if (at != args && at[-1] != ' ') continue;
        const char *val = at + length;
        if (*val < '0' || *val > '9') continue;
        char *end = nullptr;
        const unsigned long parsed = strtoul(val, &end, 10);
        if (end != val && (*end == 0 || *end == ' ')) {
            *out = parsed;
            return true;
        }
    }
    return false;
}

// Turn off every QuartzCore compression path that lays pixels out for Apple's GPU, which Turnip cannot decode (app icons
// drawn as horizontal stripes, sliced or blocky). NativeAdrenoMetalPlugin.mm holds CADeviceIsVirtualized at 0, so
// ___CADeviceUseCompression_block_invoke (iPhone18,2 24A446 cache 77BC8C63, out/ios27-cache: 0x1845406b4) answers
// "ChipID not in its no-compression table": on, unless the CFPreferences boolean CAEnableIOSurfaceCompression (CFString
// 0x1e90252e0, read with an exists flag) says false. The answer is taken once per process, so the preference is written
// here, as the plug-in loads, and not only in clientDevice() later; only when it does not already read false (no cfprefsd
// write per launch). CAEnableFramebufferCompression (CADeviceUseFramebufferCompression) matters in the render server only.
// The debug options are a second, separate gate: CAGetDebugOptionEnvVariableName is bounds-checked (NULL above option
// 292 in 24A446; 24B156 has 300 options, hooks/iPhone18,2-24B156.json) and CASetDebugOption stores a bool byte in
// _ca_debug_options, so every CA_DISABLE_* option whose name says COMPRESS or LOSSY is set by name (both builds have
// CA_DISABLE_LOSSY_TEXTURES, CA_DISABLE_COMPRESSED_CG_IMAGES and CA_DISABLE_FRAMEBUFFER_COMPRESSION), even when
// QuartzCore's init_debug read the environment before this plug-in loaded. An option set to 0 in the environment is left
// alone (an A/B). `names` gets the options set, without their CA_DISABLE_ prefix.
static bool prefIsFalse(CFStringRef key) {
    CFPropertyListRef value = CFPreferencesCopyAppValue(key, kCFPreferencesCurrentApplication);
    const bool isFalse = value && CFGetTypeID(value) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)value);
    if (value) CFRelease(value);
    return isFalse;
}
static void holdPrefFalse(CFStringRef key) {
    if (!prefIsFalse(key)) CFPreferencesSetAppValue(key, kCFBooleanFalse, kCFPreferencesCurrentApplication);
}
static bool compressionOption(const char *name) {
    return !strncmp(name, "CA_DISABLE_", 11) && (strstr(name, "COMPRESS") || strstr(name, "LOSSY"));
}
static unsigned disableAppleCompression(bool renderServer, char *names, size_t size) {
    names[0] = 0;
    holdPrefFalse(CFSTR("CAEnableIOSurfaceCompression"));
    if (renderServer) holdPrefFalse(CFSTR("CAEnableFramebufferCompression"));
    static const char *const known[] = {"CA_DISABLE_LOSSY_TEXTURES", "CA_DISABLE_COMPRESSED_CG_IMAGES",
                                        "CA_DISABLE_FRAMEBUFFER_COMPRESSION"};
    for (const char *name : known) setenv(name, "1", 0);
    auto nameFn = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
    auto setOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
    if (!nameFn || !setOption) {
        strlcpy(names, "(no CASetDebugOption)", size);
        return 0;
    }
    unsigned found = 0;
    for (unsigned option = 0; option < 1024; ++option) {
        const char *text = nameFn(option);
        if (!text || !compressionOption(text)) continue;
        const char *env = getenv(text);
        if (env && !strcmp(env, "0")) continue;
        setenv(text, "1", 0);
        setOption(option, true);
        if (found++) strlcat(names, ",", size);
        strlcat(names, text + 11, size);
    }
    return found;
}

// iDroid found that a full-screen emulated imageblock made compute blur expensive on Adreno.
// Select QuartzCore's alternate implementation, not a different resolution or a disabled effect.
static void useRenderPassBlur() {
    static const char key[] = "CA_DISABLE_COMPUTE_BLUR";
    // Honor an explicit environment choice. Also set the live option when QuartzCore has initialized early.
    if (setenv(key, "1", 0) != 0) return;
    const char *value = getenv(key);
    if (!value || strcmp(value, "1")) return;
    auto nameFn = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
    auto setOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
    if (nameFn && setOption) {
        for (unsigned option = 0; option < 1024; ++option) {
            const char *name = nameFn(option);
            if (name && !strcmp(name, key)) {
                setOption(option, true);
                os_log(OS_LOG_DEFAULT, "OneiOS rt: Core Animation render-pass blur option set");
                return;
            }
        }
    }
    os_log(OS_LOG_DEFAULT, "OneiOS rt: Core Animation render-pass blur requested in environment only");
}

__attribute__((constructor)) static void rtSwitches() {
    const char *name = getprogname();
    const bool renderServer = name && !strcmp(name, "backboardd");
    char compression[160];
    const unsigned disabled = disableAppleCompression(renderServer, compression, sizeof compression);
    char args[1024] = {};
    size_t size = sizeof(args) - 1;
    const bool haveArgs = (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0);
    if (renderServer && haveArgs && bootWord(args, "oneios-blur-render-pass=1")) useRenderPassBlur();
    if (haveArgs && bootWord(args, "oneios-dont-care=1")) setenv("METAL2VULKAN_DONT_CARE_STORES", "1", 1);
    if (haveArgs && bootWord(args, "asoft-tu-unpadded=1")) setenv("ASOFT_TU_UNPADDED", "1", 1);
    // The plug-in sets "high" later in the render server without overwriting: "default" set here first stays.
    if (haveArgs && bootWord(args, "oneios-queue-priority=0")) setenv("METAL2VULKAN_QUEUE_PRIORITY", "default", 1);
    // On 8-bit BGRA displays, default to TU_DEBUG=nocb (no concurrent binning; Turnip's autotuner selects GMEM or
    // sysmem per pass with turnip-gmem-mutable-swap.patch, matching NativeAdrenoMetalPlugin.mm). Forcing sysmem,nocb
    // left stale runs and garbled composited layers on Adreno 750 once several apps had run; keep oneios-sysmem=1 as
    // an A/B override. overwrite=0 so sheng-tu-debug= and /private/var/ngpu/tu_debug still win.
    if (!haveArgs || !strstr(args, "sheng-tu-debug=")) {
        const bool wantSysmem = haveArgs && bootWord(args, "oneios-sysmem=1");
        setenv("TU_DEBUG", wantSysmem ? "sysmem,nocb" : "nocb", 0);
    }
    // Keep backboardd's active working set warm for 2 s (rt 0026 METAL2VULKAN_IDLE_MS=2000) while capping
    // surplus idle pool memory at 96 MiB (rt 0033 METAL2VULKAN_IDLE_MAX_MIB=96, preventing Batch 12's 35-37 idle
    // blocks / 550-580 MiB burst overhang from starving host MemAvailable) and its Turnip freed-BO cache at
    // 48 + 12 MiB; turnip-idle-bo-cache.patch still trims after 30 s idle. Clients keep 16 + 8 MiB BO cache
    // (NativeAdrenoMetalPlugin.mm) and bound both idle age and idle surplus bytes. overwrite=0 so explicit
    // overrides still win.
    if (renderServer) {
        unsigned long v = 0;
        if (haveArgs && bootUInt(args, "oneios-bb-block-mib=", &v)) {
            if (v < 1) v = 1;
            if (v > 64) v = 64;
            if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) {
                char buf[24];
                snprintf(buf, sizeof buf, "%lu", v);
                setenv("METAL2VULKAN_BLOCK_MIB", buf, 0);
            }
        }
        if (haveArgs && bootUInt(args, "oneios-bb-reserve-ms=", &v) && v > 0) {
            char buf[24];
            snprintf(buf, sizeof buf, "%lu", v);
            setenv("METAL2VULKAN_FREE_RESERVE_MS", buf, 0);
        }
        if (haveArgs && bootUInt(args, "oneios-bb-idle-ms=", &v) && v > 0) {
            if (v < 50) v = 50;
            if (v > 60000) v = 60000;
            char buf[24];
            snprintf(buf, sizeof buf, "%lu", v);
            setenv("METAL2VULKAN_IDLE_MS", buf, 0);
        } else {
            setenv("METAL2VULKAN_IDLE_MS", "2000", 0);
        }
        if (haveArgs && bootUInt(args, "oneios-bb-idle-max-mib=", &v)) {
            if (v > 2048) v = 2048;
            char buf[24];
            snprintf(buf, sizeof buf, "%lu", v);
            setenv("METAL2VULKAN_IDLE_MAX_MIB", buf, 0);
        } else {
            setenv("METAL2VULKAN_IDLE_MAX_MIB", "96", 0);
        }
        if (haveArgs && bootUInt(args, "oneios-bb-bo-cache-mb=", &v)) {
            if (v < 4) v = 4;
            if (v > 128) v = 128;
            unsigned long small = v / 6;
            if (small < 2) small = 2;
            if (small > 16) small = 16;
            char buf[24], smallBuf[24];
            snprintf(buf, sizeof buf, "%lu", v);
            snprintf(smallBuf, sizeof smallBuf, "%lu", small);
            setenv("TU_DARWIN_BO_CACHE_MB", buf, 0);
            setenv("TU_DARWIN_BO_CACHE_SMALL_MB", smallBuf, 0);
        } else {
            setenv("TU_DARWIN_BO_CACHE_MB", "48", 0);
            setenv("TU_DARWIN_BO_CACHE_SMALL_MB", "12", 0);
        }
    } else if (name && !strcmp(name, "SpringBoard")) {
        // SpringBoard stays resident and draws on every gesture, notification, and transition: 8 MiB units and a
        // 15 s idle reserve + surplus idle age (capped at 32 MiB idle) keep interactive pauses from freeing and
        // re-allocating Private/Shared/Staging udmabufs while still releasing idle blocks on a still screen.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "8", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "15000", 0);
        setenv("METAL2VULKAN_IDLE_MS", "15000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "32", 0);
    } else if (name && !strcmp(name, "iconservicesagent")) {
        // iconservicesagent has a tight 15 MiB InactiveHard jetsam limit and renders icons in short bursts before
        // going inactive: holding 5 s pool reserves/surplus blocks or a 16+8 MiB Turnip freed-BO cache triggered
        // JETSAM_REASON_MEMORY_PERPROCESSLIMIT kills (93.5 MiB / 27.0 MiB in Batch 6). Keep 2 MiB blocks, fast
        // reserve/surplus eviction (300 ms / 100 ms / 4 MiB idle cap), and a 4+2 MiB Turnip BO cache so it returns
        // below 15 MiB immediately after icon generation.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "2", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "300", 0);
        setenv("METAL2VULKAN_IDLE_MS", "100", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "4", 0);
        setenv("TU_DARWIN_BO_CACHE_MB", "4", 0);
        setenv("TU_DARWIN_BO_CACHE_SMALL_MB", "2", 0);
    } else if (name && !strncmp(name, "WidgetRenderer", 14)) {
        // WidgetRenderer extensions re-render live widgets across Home Screen swipes: 4 MiB blocks, 5 s
        // reserve/surplus idle age, and a 16 MiB idle cap avoid 250 ms udmabuf churn during animations without
        // letting idle widgets hold 56 MiB spikes (Batch 12) or affecting jetsam-capped system daemons.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "4", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "5000", 0);
        setenv("METAL2VULKAN_IDLE_MS", "5000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "16", 0);
    } else if (name && strstr(name, "WebKit.GPU")) {
        // WebKit.GPU renders web tiles, canvases, and WebGL targets whose allocations cluster in 4-16 MiB (Batch 12
        // showed 145-187 blobs/10s @ 2.3-3.7 ms when block_mib=4 forced every >4 MiB tile into exact-size long
        // allocations). Boot 13 (YouTube Music) still showed 19 blobs in 16-32 MiB and 68-89 blobs made/gone per 10 s
        // (5.7-5.9 ms mean) when Turnip's default 16+8 MiB client BO cache (`tuc 16M`) could not cache >16 MiB long
        // allocations or >1 16 MiB pool block across 1-2 s pauses. Keep 16 MiB pooled units and a 48 MiB surplus idle
        // cap, widen reserve/surplus idle age to 5 s / 3 s, and raise Turnip's BO cache to 32+8 MiB (still reclaimed
        // after 30 s idle by `tu_darwin_bo_cache_trim_idle`).
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "16", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "5000", 0);
        setenv("METAL2VULKAN_IDLE_MS", "3000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "48", 0);
        setenv("TU_DARWIN_BO_CACHE_MB", "32", 0);
        setenv("TU_DARWIN_BO_CACHE_SMALL_MB", "8", 0);
    } else if (name && !strcmp(name, "MobileSafari")) {
        // MobileSafari's UI process uses modest GPU memory (~14 MiB; heavy web/WebGL rendering runs in WebKit.GPU):
        // keep 4 MiB blocks, 2 s reserve/idle age, and a 16 MiB idle cap.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "4", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "2000", 0);
        setenv("METAL2VULKAN_IDLE_MS", "2000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "16", 0);
    } else if (name && strstr(name, "Poster")) {
        // Wallpaper gallery and Lock Screen poster processes (PosterBoard, MercuryPosterExtension, WeatherPoster,
        // AegirPoster, CollectionsPoster, etc.) run 6-9 concurrent Metal clients during gallery browsing under
        // 130-150 MiB per-process jetsam limits. In boot11, holding the generic 1 s reserve / 16 MiB per-class idle
        // cap + 16+8 MiB Turnip freed-BO cache across concurrent posters drove host GPU blobs from 1,314 -> 2,583 MiB
        // (1,834 MiB wired IOKIT, 124 MiB free RAM, 208 jetsam kills, 176% kernel_task, and 0x8BADF00D watchdog kills
        // on AegirPoster and WeatherPoster). Keep 4 MiB blocks, tighter reserve/surplus eviction (500 ms / 200 ms /
        // 4 MiB idle cap), and an 8+4 MiB Turnip BO cache so finished gallery previews return wired RAM promptly.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "4", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "500", 0);
        setenv("METAL2VULKAN_IDLE_MS", "200", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "4", 0);
        setenv("TU_DARWIN_BO_CACHE_MB", "8", 0);
        setenv("TU_DARWIN_BO_CACHE_SMALL_MB", "4", 0);
    } else {
        // Default client/daemon pooled GPU memory (rt 0019 + 0026 + 0033): 4 MiB blocks, 1 s reserve age, default
        // 250 ms surplus idle age, and a 16 MiB idle cap so memory-capped background daemons (cameracaptured,
        // extensions) release idle GPU allocations promptly and stay below per-process jetsam limits; backboardd
        // keeps 16 MiB, 2 s idle / 96 MiB idle cap, and 48/12 MiB BO cache. overwrite=0, and
        // /private/var/ngpu/debug/block-mib (the plug-in's boundPooledBlocks(), which runs later with overwrite=0
        // too) still wins when present.
        if (access("/private/var/ngpu/debug/block-mib", R_OK) != 0) setenv("METAL2VULKAN_BLOCK_MIB", "4", 0);
        setenv("METAL2VULKAN_FREE_RESERVE_MS", "1000", 0);
        setenv("METAL2VULKAN_IDLE_MAX_MIB", "16", 0);
    }
    const char *tu = getenv("TU_DEBUG");
    const char *dc = getenv("METAL2VULKAN_DONT_CARE_STORES");
    const char *qp = getenv("METAL2VULKAN_QUEUE_PRIORITY");
    const char *block = getenv("METAL2VULKAN_BLOCK_MIB");
    const char *reserve = getenv("METAL2VULKAN_FREE_RESERVE_MS");
    const char *idle = getenv("METAL2VULKAN_IDLE_MS");
    const char *idleMax = getenv("METAL2VULKAN_IDLE_MAX_MIB");
    os_log(OS_LOG_DEFAULT,
           "OneiOS rt switches: TU_DEBUG=%{public}s dont_care=%{public}s queue_priority=%{public}s block_mib=%{public}s "
           "free_reserve_ms=%{public}s idle_ms=%{public}s idle_max_mib=%{public}s ca_disable=%u(%{public}s) "
           "iosurface_compression=%{public}s bootargs=%d",
           tu ? tu : "(unset)", dc ? dc : "0", qp ? qp : "(default)", block ? block : "(default)",
           reserve ? reserve : "(default)", idle ? idle : "(default)", idleMax ? idleMax : "(default)",
           disabled, compression, prefIsFalse(CFSTR("CAEnableIOSurfaceCompression")) ? "off" : "on?", haveArgs ? 1 : 0);
}

}  // namespace oneios_rt
