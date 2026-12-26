/* liba7: IOMobileFramebuffer. The selectors are the same numbers except what is below; each names the iOS 7
 * function that makes the call and the iOS 16.7 function that shows what the kernel takes today. */
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <mach/mach_time.h>
#include "a7.h"
#include "a7_conv.h"

/* mach_continuous_time has no symbol on iOS 7: mach trap -4 (_mach_continuous_time_kernel, iOS 16 libsystem_kernel) */
static uint64_t continuous_delta(void)
{
    register uint64_t x0 __asm__("x0");
    register uint64_t x16 __asm__("x16") = (uint64_t)-4;
    __asm__ volatile("svc #0x80" : "=r"(x0), "+r"(x16) : : "x1", "x17", "memory", "cc");
    uint64_t c = x0, a = mach_absolute_time();
    return c > a ? c - a : 0;
}

/* ---- vsync callback: the kernel stamps the middle time in continuous time, iOS 16 converts it back with
 * _kern_egest_timestamp before the client sees it (_IOMobileFramebufferVsyncNotifyFunc); iOS 7 does not. ---- */
typedef void (*async_fn)(void *refcon, IOReturn result, void **args, uint32_t n);
struct vsync_ref { uint64_t func, refcon; struct vsync_ref *next; };
static struct vsync_ref *vsync_refs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void vsync_thunk(void *refcon, IOReturn result, void **args, uint32_t n)
{
    struct vsync_ref *r = refcon;
    void *copy[16];
    if (args && n >= 4 && n <= 16) {
        for (uint32_t i = 0; i < n; i++) copy[i] = args[i];
        uint64_t t = (uint64_t)(uint32_t)(uintptr_t)args[2] | (uint64_t)(uint32_t)(uintptr_t)args[3] << 32;
        uint64_t d = continuous_delta();
        if (t > d) t -= d;
        copy[2] = (void *)(uintptr_t)(uint32_t)t;
        copy[3] = (void *)(uintptr_t)(uint32_t)(t >> 32);
        args = copy;
    }
    ((async_fn)(uintptr_t)r->func)((void *)(uintptr_t)r->refcon, result, args, n);
}
static struct vsync_ref *vsync_ref(uint64_t func, uint64_t refcon)
{
    pthread_mutex_lock(&lock);
    struct vsync_ref *r = vsync_refs;
    while (r && (r->func != func || r->refcon != refcon)) r = r->next;
    if (!r && (r = malloc(sizeof(*r)))) {          /* kept for good: a message may still be on its way */
        r->func = func; r->refcon = refcon; r->next = vsync_refs; vsync_refs = r;
    }
    pthread_mutex_unlock(&lock);
    return r;
}

static kern_return_t done(const char *what, uint32_t sel, kern_return_t kr)
{
    if (kr) a7_log_once(what, sel, kr);
    return kr;
}

/* notification types. iOS 7: vsync 0, hot plug 1, CRC 2, HDCP 3 (_kern_Get*RunLoopSource). iOS 16: the type is
 * also the port's type: hot plug 0 (_IOMobileFramebufferGetHotPlugRunLoopSource), vsync 5 (...GetVSync...). */
#define N16_HOTPLUG 0
#define N16_VSYNC   5

/* iOS 16 _kern_EnableNotifications / _kern_DisableNotifications: selector 72 {func, refcon, type, 0};
 * disable is {0, 0, type, 0}. */
static kern_return_t notify(mach_port_t conn, uint32_t sel7, uint64_t func, uint64_t refcon, uint64_t type)
{
    uint64_t k[4] = { func, refcon, type, 0 };
    return done("notifications", sel7, IOConnectCallScalarMethod(conn, 72, k, 4, NULL, NULL));
}

kern_return_t a7d_CallScalarMethod(mach_port_t conn, uint32_t sel, const uint64_t *in, uint32_t inCnt,
                             uint64_t *out, uint32_t *outCnt)
{
    switch (sel) {
    case 3: {                 /* default surface. iOS 7 _kern_GetLayerDefaultSurface: no input. iOS 16: two
                               * scalars, the canvas size (fb+0x4f4/+0x4f8). We pass the display size (sel 8). */
        uint64_t size[2] = { 0, 0 };
        uint32_t n = 2;
        done("display size", 8, IOConnectCallScalarMethod(conn, 8, NULL, 0, size, &n));
        return done("default surface", sel, IOConnectCallScalarMethod(conn, 3, size, 2, out, outCnt));
    }
    case 9: {                 /* vsync {func, refcon}: _kern_Enable/DisableVSyncNotifications */
        if (inCnt < 2) break;
        uint64_t func = in[0], refcon = in[1];
        if (func) {
            struct vsync_ref *r = vsync_ref(func, refcon);
            if (r) { func = (uint64_t)(uintptr_t)vsync_thunk; refcon = (uint64_t)(uintptr_t)r; }
        }
        return notify(conn, sel, func, refcon, N16_VSYNC);
    }
    case 21:                  /* hot plug {func, refcon}: _kern_EnableHotPlugDetectNotifications; same callback */
        if (inCnt < 2) break;
        return notify(conn, sel, in[0], in[1], N16_HOTPLUG);
    case 45: case 46:         /* iOS 7 _kern_SwapBegin/SwapEnd: only for its wireless mirror display; today's
                               * numbers 45/46 are something else */
        a7_log_once("swap extra answered locally", sel, 0);
        return 0;
    case 49: {                /* brightness correction. iOS 7 _kern_SetBrightnessCorrection: 49 {v}. iOS 16: 50
                               * {v, fb+0x660} (49 is SurfaceIsReplaceable now). fb+0x660 is sent as 0. */
        if (!inCnt) break;
        uint64_t k[2] = { in[0], 0 };
        return done("brightness", sel, IOConnectCallScalarMethod(conn, 50, k, 2, NULL, NULL));
    }
    }
    return done("IOMobileFramebuffer scalar", sel, IOConnectCallScalarMethod(conn, sel, in, inCnt, out, outCnt));
}

static unsigned at32(const uint8_t *p, unsigned at) { return a7_r32(p, at); }

kern_return_t a7d_CallStructMethod(mach_port_t conn, uint32_t sel, const void *ins, size_t insSize,
                             void *outs, size_t *outsSize)
{
    if (sel == 5 && insSize == A7_SWAP7_SIZE) {     /* _kern_SwapEnd: 0x138 -> 0x46c */
        uint8_t k[A7_SWAP16_SIZE];
        a7_swap_7to16(ins, k, continuous_delta());
        kern_return_t kr = IOConnectCallStructMethod(conn, 5, k, sizeof(k), outs, outsSize);
        static int said;
        if (kr && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 6)
            a7_log("refused swap: updated %x disabled %x surfaces %x %x %x %x background %x transform %x source %u,%u %ux%u to %u,%u %ux%u",
                   a7_r32(k, W16_UPDATED), a7_r32(k, W16_DISABLED), a7_r32(k, W16_SURF), a7_r32(k, W16_SURF + 4), a7_r32(k, W16_SURF + 8),
                   a7_r32(k, W16_SURF + 12), a7_r32(k, W16_BG), a7_r32(k, W16_TRANSFORM), at32(k, W16_SRC), at32(k, W16_SRC + 4), at32(k, W16_SRC + 8),
                   at32(k, W16_SRC + 12), at32(k, W16_DST), at32(k, W16_DST + 4), at32(k, W16_DST + 8), at32(k, W16_DST + 12));
        return done("swap end", sel, kr);
    }
    return done("IOMobileFramebuffer struct", sel, IOConnectCallStructMethod(conn, sel, ins, insSize, outs, outsSize));
}

kern_return_t a7d_SetNotificationPort(io_connect_t conn, uint32_t type, mach_port_t port, uintptr_t ref)
{
    if (type > 1) {           /* CRC / HDCP: their types today are not known; registering a guess would feed
                               * another kind of message to their handler */
        a7_log_once("notification port ignored", type, 0);
        return 0;
    }
    return done("notification port", type,
                IOConnectSetNotificationPort(conn, type == 0 ? N16_VSYNC : N16_HOTPLUG, port, ref));
}

/* iOS 7 finds the panel by its driver's class, AppleCLCD (IOMobileFramebuffer, QuartzCore, UIKit, Celestial, VideoToolbox). Today's
 * panel driver answers to the family's name, which is what iOS 16 asks for, and iOS 7 itself where it opens the display. */
CFMutableDictionaryRef a7d_ServiceMatching(const char *name)
{
    if (!name || strcmp(name, "AppleCLCD")) return IOServiceMatching(name);
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
        io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOMobileFramebuffer"));
        io_name_t c = "none";
        if (s) { IOObjectGetClass(s, c); IOObjectRelease(s); }
        a7_log("the panel: %s", c);
    }
    return IOServiceMatching("IOMobileFramebuffer");
}
