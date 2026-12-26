/* liba7: IOSurface. iOS 7's selectors and records on top of today's IOSurfaceRootUserClient, called the way
 * iOS 16.7's IOSurface.framework calls it. The iOS 7 side of each case names the function in the iOS 7 cache,
 * the kernel side the function in iOS 16.7.16's. */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <IOKit/IOCFSerialize.h>
#include <IOKit/IOCFUnserialize.h>
#include "a7.h"
#include "a7_conv.h"

#define kR_Error       0xe00002bc
#define kR_NoMemory    0xe00002bd
#define kR_TooLarge    0xe00002db  /* iOS 7 _IOSurfaceClientCopyValue grows its buffer on this one */

/* ---- one entry per surface id this process has mapped ---- */
struct a7_surf {
    uint8_t page7[SH7_SIZE] __attribute__((aligned(8)));
    const volatile uint8_t *real;      /* the kernel's shared page, from the reply's +8 */
    uint32_t id, attr_min;
    struct a7_surf *next;
};
static struct a7_surf *table[256], *freelist;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t main_conn;

static struct a7_surf *find_locked(uint32_t id)
{
    struct a7_surf *s = table[id & 255];
    while (s && s->id != id) s = s->next;
    return s;
}
static void refresh(uint32_t id)
{
    pthread_mutex_lock(&lock);
    struct a7_surf *s = find_locked(id);
    if (s && s->real) a7_shared_16to7(s->real, s->page7, s->attr_min);
    pthread_mutex_unlock(&lock);
}
/* a reply converted into iOS 7's struct at out (= record + 8) */
static void record(const uint8_t *in16, void *out7)
{
    uint32_t id = a7_r32(in16, S16_ID);
    int mapped = a7_r64(in16, S16_BASE) != UINT64_MAX;
    pthread_mutex_lock(&lock);
    struct a7_surf *s = find_locked(id);
    if (!s && mapped) {
        if (freelist) { s = freelist; freelist = s->next; }
        else s = malloc(sizeof(*s));
        if (s) {
            memset(s, 0, sizeof(*s));
            s->id = id; s->next = table[id & 255]; table[id & 255] = s;
        }
    }
    if (s && mapped) {
        s->real = (const volatile uint8_t *)(uintptr_t)a7_r64(in16, S16_SHARED);
        if (s->real) a7_shared_16to7(s->real, s->page7, s->attr_min);
    }
    a7_surface_16to7(in16, out7, s ? s->page7 : NULL);
    pthread_mutex_unlock(&lock);
}
static void forget(uint32_t id)
{
    pthread_mutex_lock(&lock);
    for (struct a7_surf **p = &table[id & 255]; *p; p = &(*p)->next)
        if ((*p)->id == id) {
            struct a7_surf *s = *p;
            *p = s->next; s->real = NULL; s->next = freelist; freelist = s;
            break;
        }
    pthread_mutex_unlock(&lock);
}

static kern_return_t done(const char *what, uint32_t sel, kern_return_t kr)
{
    if (kr) a7_log_once(what, sel, kr);
    return kr;
}

/* A kernel call that answers with the 0xa68-byte struct; on success it lands in iOS 7's 0x548 bytes. */
static kern_return_t struct_reply(mach_port_t conn, uint32_t sel7, uint32_t sel16, const uint64_t *in, uint32_t inCnt,
                                  const void *ins, size_t insSize, void *outs, size_t *outsSize)
{
    uint8_t *k = calloc(1, A7_SURF16_SIZE);
    size_t n = A7_SURF16_SIZE;
    if (!k || !outs || !outsSize || *outsSize < A7_SURF7_SIZE) { free(k); return done("surface struct", sel7, kR_NoMemory); }
    kern_return_t kr = IOConnectCallMethod(conn, sel16, in, inCnt, ins, insSize, NULL, NULL, k, &n);
    if (!kr) { record(k, outs); *outsSize = A7_SURF7_SIZE; }
    free(k);
    /* iOS 7 _IOSurfaceClientLookup: a surface that is gone is an ordinary answer */
    return sel7 == 6 ? kr : done("surface call", sel7, kr);
}

/* iOS 7 asks for memory regions and tiling that only its own GPU stack had. */
static const void *filter_create(const void *xml, size_t len, size_t *outLen, CFDataRef *hold)
{
    static const char *drop[] = {
        "IOSurfaceMemoryRegion",   /* QuartzCore CA::WindowServer::IOSurface::allocate_surface: "PurpleGfxMem" */
        "IOSurfaceBufferTileMode", /* same function: kCFBooleanTrue */
    };
    *outLen = len; *hold = NULL;
    CFTypeRef o = IOCFUnserialize(xml, kCFAllocatorDefault, 0, NULL);
    if (!o) return xml;
    if (CFGetTypeID(o) == CFDictionaryGetTypeID()) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(NULL, 0, o);
        int hit = 0;
        for (unsigned i = 0; d && i < sizeof(drop) / sizeof(drop[0]); i++) {
            CFStringRef key = CFStringCreateWithCString(NULL, drop[i], kCFStringEncodingASCII);
            if (CFDictionaryContainsKey(d, key)) {
                static int told;
                CFDictionaryRemoveValue(d, key); hit = 1;
                if (!(told & (1 << i))) { told |= 1 << i; a7_log("create: dropped %s", drop[i]); }
            }
            CFRelease(key);
        }
        if (hit) *hold = IOCFSerialize(d, 0);
        if (d) CFRelease(d);
    }
    CFRelease(o);
    if (!*hold) return xml;
    *outLen = (size_t)CFDataGetLength(*hold);
    return CFDataGetBytePtr(*hold);
}

/* ---- values. iOS 16 reads them all (_IOSurfaceClientUpdateNonBulkValueCache: selector 10, 9 bytes
 * {id, 0, ""}, reply {u32, u32 seed, serialised dictionary}); iOS 7 wants one value, or all, as XML. ---- */
static kern_return_t copy_values(mach_port_t conn, uint32_t sel7, const uint8_t *ins, size_t insSize,
                                 void *outs, size_t *outsSize)
{
    if (!ins || insSize < 5 || !outs || !outsSize) return done("copy value", sel7, kR_Error);
    uint32_t id = a7_r32(ins, 0);
    const char *key = (const char *)ins + 4;   /* iOS 7: {id, key, NUL}; CopyAllValues sends an empty key */
    size_t cap = 0x10000, n = 0;
    uint8_t *k = NULL, req[9] = { 0 };
    kern_return_t kr;
    a7_w32(req, 0, id);
    /* iOS 16 asks the kernel only when the shared page says there are values (+0x28) */
    pthread_mutex_lock(&lock);
    struct a7_surf *e = find_locked(id);
    int none = e && e->real && !a7_r32((const void *)e->real, SH16_ATTR);
    pthread_mutex_unlock(&lock);
    if (none) { *outsSize = 0; return 0; }
    for (;;) {
        k = malloc(cap);
        if (!k) return done("copy value", sel7, kR_NoMemory);
        n = cap;
        kr = IOConnectCallMethod(conn, 10, NULL, 0, req, sizeof(req), NULL, NULL, k, &n);
        if (kr != (kern_return_t)kR_TooLarge || cap >= 0x1000000) break;
        free(k); cap *= 4;
    }
    refresh(id);
    if (kr) { free(k); return done("copy value", sel7, kr); }

    const void *xml = NULL;
    char *conv = NULL;
    if (n > 8) {
        const uint8_t *p = k + 8; size_t pn = n - 8;
        if (pn >= 4 && a7_r32(p, 0) == 0xd3) {
            size_t xc = pn * 8 + 4096;
            struct a7_x *x = malloc(sizeof(*x));
            conv = malloc(xc);
            if (x && conv && a7_bin2xml(p, pn, conv, xc, x)) xml = conv;
            else a7_log_once("copy value: binary reply not converted", sel7, kR_Error);
            free(x);
        } else if (memchr(p, 0, pn)) xml = p;
        else a7_log_once("copy value: reply without NUL", sel7, kR_Error);
    }
    CFTypeRef all = xml ? IOCFUnserialize(xml, kCFAllocatorDefault, 0, NULL) : NULL;
    CFDataRef data = NULL;
    if (all && CFGetTypeID(all) == CFDictionaryGetTypeID()) {
        CFTypeRef v = all;
        if (*key) {
            CFStringRef ck = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
            v = ck ? CFDictionaryGetValue(all, ck) : NULL;
            if (ck) CFRelease(ck);
        }
        if (v) data = IOCFSerialize(v, 0);
    }
    kr = 0;
    if (!data) *outsSize = 0;                  /* iOS 7 returns NULL for an empty reply */
    else if ((size_t)CFDataGetLength(data) <= *outsSize) {
        memcpy(outs, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
        *outsSize = (size_t)CFDataGetLength(data);
    } else {                                   /* make the next buffer iOS 7 sizes from the page big enough */
        pthread_mutex_lock(&lock);
        struct a7_surf *s = find_locked(id);
        uint32_t need = (uint32_t)CFDataGetLength(data) + 0x1000;
        if (s && need > s->attr_min && need < 0xf00000) { s->attr_min = need; kr = kR_TooLarge; }
        else kr = kR_Error;
        pthread_mutex_unlock(&lock);
        refresh(id);
    }
    if (data) CFRelease(data);
    if (all) CFRelease(all);
    free(conv); free(k);
    return kr;
}

/* iOS 7 {id u32, data} -> iOS 16 {id u32, 0 u32, data} (_IOSurfaceClientSetValue: len+8, RemoveValue: len+9,
 * CopyDataValueBytes: len+9). The reply of set/remove is the value seed, which iOS 7 does not ask for. */
static kern_return_t shifted(mach_port_t conn, uint32_t sel7, uint32_t sel16, const uint8_t *ins, size_t insSize,
                             void *outs, size_t *outsSize, int seedReply)
{
    if (!ins || insSize < 4) return done("value", sel7, kR_Error);
    uint8_t *k = calloc(1, insSize + 4);
    if (!k) return done("value", sel7, kR_NoMemory);
    memcpy(k, ins, 4);
    memcpy(k + 8, ins + 4, insSize - 4);
    uint32_t seed = 0; size_t sn = 4;
    kern_return_t kr = IOConnectCallMethod(conn, sel16, NULL, 0, k, insSize + 4, NULL, NULL,
                                           seedReply ? &seed : outs, seedReply ? &sn : outsSize);
    refresh(a7_r32(ins, 0));
    free(k);
    return done("value", sel7, kr);
}

kern_return_t a7s_CallMethod(mach_port_t conn, uint32_t sel, const uint64_t *in, uint32_t inCnt, const void *ins,
                             size_t insSize, uint64_t *out, uint32_t *outCnt, void *outs, size_t *outsSize)
{
    kern_return_t kr;
    const uint8_t *b = ins;

    /* iOS 7 _IOSurfaceClientLookupFromMachPort: selector 0 with no input, on the port itself.
     * iOS 16: selector 34 {port} on the framework's own connection. */
    if (sel == 0 && !inCnt && !insSize && outsSize && *outsSize == A7_SURF7_SIZE) {
        /* iOS 7 holds its own mutex here, so the connection cannot be fetched by a call into the framework */
        if (!main_conn) return done("lookup port: no IOSurface connection seen yet", 34, kR_Error);
        uint64_t port = conn;
        return struct_reply(main_conn, 0x100, 34, &port, 1, NULL, 0, outs, outsSize);
    }
    main_conn = conn;

    switch (sel) {
    case 0: {                 /* create. iOS 16 _IOSurfaceClientCreateChild: scalar parent id, struct properties */
        uint64_t parent = 0;
        size_t len; CFDataRef hold;
        const void *p = filter_create(ins, insSize, &len, &hold);
        kr = struct_reply(conn, 0, 0, &parent, 1, p, len, outs, outsSize);
        if (hold) CFRelease(hold);
        return kr;
    }
    case 1: {                 /* release. iOS 16 _IOSurfaceClientRelease: trap 4 (id), then trap 5 (id) */
        if (!inCnt) break;
        uint32_t id = (uint32_t)in[0];
        kr = a7_trap1(conn, 4, id);
        kern_return_t kr2 = a7_trap1(conn, 5, id);
        forget(id);
        return done("release", sel, kr ? kr : kr2);
    }
    case 2: case 3: case 4: case 5: {
        /* lock/unlock [plane]: struct {id, options, plane}. iOS 16 _IOSurfaceClientLock/Unlock: traps 2/3
         * (id, options, &seed). The kernel has no per-plane lock: the whole surface is locked. */
        if (!b || insSize < 8) break;
        uint32_t id = a7_r32(b, 0), seed = 0;
        int unlock = sel & 1;
        kr = a7_trap3(conn, unlock ? 3 : 2, id, a7_r32(b, 4), (uintptr_t)&seed);
        refresh(id);
        if (kr) return done("lock", sel, kr);
        if (unlock) {                                   /* reply: the seed (4 bytes) */
            if (outs && outsSize && *outsSize >= 4) a7_w32(outs, 0, seed);
        } else if (outs) {                              /* reply: the whole record; iOS 7 reads the seed from it */
            a7_w32(outs, S7_SEED, seed);
            uint32_t n = a7_r32(outs, S7_PLANECOUNT);
            for (uint32_t i = 0; i < n && i < A7_PLANES7_MAX; i++)
                a7_w32(outs, S7_PLANE0 + i * S7_PLANE_STRIDE + P7_SEED, seed);
        }
        return 0;
    }
    case 6:                   /* lookup {id}. iOS 16 _IOSurfaceClientLookup: selector 4 */
        return struct_reply(conn, 6, 4, in, inCnt, NULL, 0, outs, outsSize);
    case 7:                   /* YCbCr matrix {id, m}. _IOSurfaceClientSetYCbCrMatrix: 5 */
        kr = IOConnectCallMethod(conn, 5, in, inCnt, NULL, 0, out, outCnt, NULL, NULL);
        if (inCnt) refresh((uint32_t)in[0]);
        return done("ycbcr", sel, kr);
    case 8:                   /* wrap client image, same 0x20 bytes. _IOSurfaceClientWrapClientImage: 6 */
        return struct_reply(conn, 8, 6, in, inCnt, ins, insSize, outs, outsSize);
    case 9:                   /* wrap client memory {ptr, size}. _IOSurfaceClientWrapClientMemory: 7 */
        return struct_reply(conn, 9, 7, in, inCnt, ins, insSize, outs, outsSize);
    case 11:                  /* set value {id, XML [value, key]}. _IOSurfaceClientSetValue: 9 */
        return shifted(conn, sel, 9, b, insSize, NULL, NULL, 1);
    case 12:                  /* copy value / all values */
        return copy_values(conn, sel, b, insSize, outs, outsSize);
    case 13:                  /* remove value {id, key, NUL}. _IOSurfaceClientRemoveValue: 11 */
        return shifted(conn, sel, 11, b, insSize, NULL, NULL, 1);
    case 14: case 15:         /* bind accel {id, accel, mask [, plane]}. _IOSurfaceClientBindAccel: 12; no plane form */
        if (inCnt < 3) break;
        kr = IOConnectCallMethod(conn, 12, in, 3, NULL, 0, out, outCnt, NULL, NULL);
        refresh((uint32_t)in[0]);
        return done("bind accel", sel, kr);
    case 16: {                /* limits. iOS 16 __iosConnectInitalize: 13, 0x18 bytes; iOS 7 takes 0x14, same fields
                               * (GetPropertyMaximum/Alignment on both sides index them the same way) */
        uint8_t k[0x18] = { 0 }; size_t n = sizeof(k);
        kr = IOConnectCallMethod(conn, 13, NULL, 0, NULL, 0, NULL, NULL, k, &n);
        if (!kr && outs && outsSize) {
            size_t m = *outsSize < 0x14 ? *outsSize : 0x14;
            memcpy(outs, k, m); *outsSize = m;
        }
        return done("limits", sel, kr);
    }
    case 17: case 18:         /* use count. _IOSurfaceClientIncrement/DecrementUseCountForCategory: trap 0/1 (id, 0) */
        if (!inCnt) break;
        kr = a7_trap2(conn, sel - 17, (uint32_t)in[0], 0);
        refresh((uint32_t)in[0]);
        return done("use count", sel, kr);
    case 22:                  /* log string. _IOSurfaceLog: 19 */
        return done("log", sel, IOConnectCallMethod(conn, 19, in, inCnt, ins, insSize, out, outCnt, outs, outsSize));
    case 23:                  /* purgeable {id, state} -> old state. _IOSurfaceClientSetPurgeable: 20 */
        kr = IOConnectCallMethod(conn, 20, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
        return done("purgeable", sel, kr);
    case 24:                  /* set tiled {id, v}. _IOSurfaceClientSetTiled: 22 */
        kr = IOConnectCallMethod(conn, 22, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
        return done("set tiled", sel, kr);
    case 25: {                /* is tiled. iOS 16 _IOSurfaceClientIsTiled has no call: shared page +0x14 */
        if (!inCnt || !out || !outCnt || !*outCnt) break;
        pthread_mutex_lock(&lock);
        struct a7_surf *s = find_locked((uint32_t)in[0]);
        out[0] = s && s->real ? s->real[SH16_TILED] : 0;
        pthread_mutex_unlock(&lock);
        *outCnt = 1;
        return 0;
    }
    case 26:                  /* timestamp {id, pad, u64, XML}: same layout. _IOSurfaceClientSetTimestamp: 24 */
        kr = IOConnectCallMethod(conn, 24, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
        return done("timestamp", sel, kr);
    case 27:                  /* tile format. _IOSurfaceClientGetTileFormat: 25 */
        kr = IOConnectCallMethod(conn, 25, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
        return done("tile format", sel, kr);
    case 28: {                /* data value bytes {id, key, NUL}. _IOSurfaceClientCopyDataValueBytes: 26 */
        size_t cap = outsSize ? *outsSize : 0;
        kr = shifted(conn, sel, 26, b, insSize, outs, outsSize, 0);
        if (kr == (kern_return_t)kR_TooLarge && outsSize) *outsSize = cap;
        return kr;
    }
    case 21:                  /* remove notify {0, ref, 0}. _IOSurfaceClientRemoveSurfaceNotify: 18 */
        kr = IOConnectCallMethod(conn, 18, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
        return done("remove notify", sel, kr);
    }
    /* anything else goes through unchanged */
    kr = IOConnectCallMethod(conn, sel, in, inCnt, ins, insSize, out, outCnt, outs, outsSize);
    a7_log_once("IOSurface: unknown selector", sel, kr);
    return kr;
}

kern_return_t a7s_CallAsyncMethod(mach_port_t conn, uint32_t sel, mach_port_t wake, uint64_t *ref, uint32_t refCnt,
                             const uint64_t *in, uint32_t inCnt, const void *ins, size_t insSize,
                             uint64_t *out, uint32_t *outCnt, void *outs, size_t *outsSize)
{
    main_conn = conn;
    /* set surface notify: iOS 7 _IOSurfaceClientSetSurfaceNotify sel 20, iOS 16 sel 17, same reference and struct */
    uint32_t to = sel == 20 ? 17 : sel;
    kern_return_t kr = IOConnectCallAsyncMethod(conn, to, wake, ref, refCnt, in, inCnt, ins, insSize,
                                                out, outCnt, outs, outsSize);
    if (kr || sel != 20) a7_log_once("IOSurface async", sel, kr);
    return kr;
}

/* iOS 7 _IOSurfaceClientCreateMachPort opens a user client whose "type" is the surface id and uses it as the port.
 * iOS 16 _IOSurfaceClientCreateMachPortWithOptions: selector 35 {id, options} -> port. The framework's own open
 * is type 0 (__iosConnectInitalize), and so is the accelerator's (_IOSurfaceAcceleratorCreate). */
kern_return_t a7s_ServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *conn)
{
    if (!type) return IOServiceOpen(service, task, type, conn);
    if (!main_conn && a7_orig_IOSurfaceClientLookup)
        a7_orig_IOSurfaceClientLookup(0);      /* no surface 0: only makes the framework show us its connection */
    if (!main_conn) return done("mach port: no IOSurface connection", 35, kR_Error);
    uint64_t in[2] = { type, 0 }, port = 0;
    uint32_t n = 1;
    kern_return_t kr = IOConnectCallMethod(main_conn, 35, in, 2, NULL, 0, &port, &n, NULL, NULL);
    if (!kr) *conn = (io_connect_t)port;
    return done("mach port", 35, kr);
}

/* ---- the getters that read the shared page without a call: refresh our copy, then run Apple's code ---- */
uint32_t (*a7_orig_IOSurfaceGetID)(void *);
uint32_t (*a7_orig_IOSurfaceClientLookup)(uint32_t);
typedef uintptr_t (*fn4)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);

#define GETTERS(X) \
    X(IOSurfaceGetSeed, 0) X(IOSurfaceGetSeedOfPlane, 0) X(IOSurfaceIsInUse, 0) X(IOSurfaceGetYCbCrMatrix, 0) \
    X(IOSurfaceNeedsBindAccel, 0) X(IOSurfaceNeedsBindAccelOnPlane, 0) X(IOSurfaceBindAccel, 0) \
    X(IOSurfaceBindAccelOnPlane, 0) \
    X(IOSurfaceClientGetSeed, 1) X(IOSurfaceClientGetSeedOfPlane, 1) X(IOSurfaceClientIsInUse, 1) \
    X(IOSurfaceClientGetYCbCrMatrix, 1) X(IOSurfaceClientNeedsBindAccel, 1) X(IOSurfaceClientNeedsBindAccelOnPlane, 1) \
    X(IOSurfaceClientBindAccel, 1) X(IOSurfaceClientBindAccelOnPlane, 1)

/* client records carry the id at +0x18 (_IOSurfaceClientGetID); IOSurfaceRef goes through IOSurfaceGetID */
#define DEF(name, client) \
    static void *o_##name; \
    static uintptr_t a_##name(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) \
    { \
        if (a) refresh(client ? a7_r32((const void *)a, 0x18) : \
                       a7_orig_IOSurfaceGetID ? a7_orig_IOSurfaceGetID((void *)a) : 0); \
        return ((fn4)o_##name)(a, b, c, d); \
    }
GETTERS(DEF)

#define ROW(name, client) { "_" #name, (void *)a_##name, &o_##name },
struct a7_getter a7_getters[] = { GETTERS(ROW) };
const unsigned a7_getter_count = sizeof(a7_getters) / sizeof(a7_getters[0]);
