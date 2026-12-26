/* liba7: how it gets in. No code is patched: in every loaded image the pointer slots (__la_symbol_ptr, __got)
 * are compared with the functions we stand in for and overwritten.
 *   IOSurface.framework            IOConnectCallMethod, IOConnectCallAsyncMethod, IOServiceOpen
 *   IOMobileFramebuffer.framework  IOConnectCallScalarMethod, IOConnectCallStructMethod, IOConnectSetNotificationPort
 *   wifid                          ioctl (a7_wifi.h)
 *   every image                    IOServiceMatching (the panel's class), the IOSurface getters of a7_getters (they read the shared page)
 * A slot matches when it holds the function's address (the shared cache: already bound) or, through the indirect
 * symbol table, when it is named after it (a lazy pointer not bound yet). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <mach-o/dyld.h>
#include "a7.h"
#include "a7_rebind.h"
#include "a7_wifi.h"

void a7_log(const char *fmt, ...)
{
    char line[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    /* the console, not syslog(3): iOS 7's waits for syslogd's answer, and a message may come before syslogd runs */
    char out[300];
    int n = snprintf(out, sizeof(out), "a7: %s[%d]: %s\n", getprogname(), getpid(), line);
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (n > (int)sizeof(out) - 1) n = sizeof(out) - 1;
    write(fd >= 0 ? fd : 2, out, n);
    if (fd >= 0) close(fd);
}

void a7_log_once(const char *what, uint32_t sel, kern_return_t kr)
{
    static struct { const char *what; uint32_t sel; kern_return_t kr; } seen[128];
    static unsigned count;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    unsigned i = 0;
    while (i < count && !(seen[i].what == what && seen[i].sel == sel && seen[i].kr == kr)) i++;
    int new = i == count && count < 128;
    if (new) { seen[count].what = what; seen[count].sel = sel; seen[count].kr = kr; count++; }
    pthread_mutex_unlock(&m);
    if (new) a7_log("%s: selector %u kr 0x%x", what, sel, (unsigned)kr);
}

static const struct mach_header *self_header;
static struct a7_swap getters[32];
static unsigned ngetters;

/* wifid's ioctl: errno stays the driver's, and the first few refusals of each request are on the console */
static int wifi_call(int fd, unsigned long request, void *arg) { return ioctl(fd, request, arg); }
#ifdef A7_WIFI_LOG
static volatile uint8_t *wifi_logging;      /* 11D257's flag for its lines to SCLog */
#endif
static int wifi_ioctl(int fd, unsigned long request, ...)
{
#ifdef A7_WIFI_LOG
    if (wifi_logging) *wifi_logging = 1;
#endif
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    int e = a7w_ioctl_with(wifi_call, fd, request, arg), saved = errno;
    unsigned long q = request & 0xffffffffu;
    if (e && arg && (q == A7W_SET || q == A7W_GET)) {
        const struct a7w_req *r = arg;
        a7_log_once(q == A7W_SET ? "wifi: set" : "wifi: get", (uint32_t)r->type, saved);
    }
    errno = saved;
    return e;
}

#ifdef A7_WIFI_LOG           /* diagnosis: wifid's own log lines on the console */
static void wifi_sclog(int yes, int level, CFStringRef fmt, ...)
{
    char t[220];
    va_list ap;
    va_start(ap, fmt);
    CFStringRef s = CFStringCreateWithFormatAndArguments(NULL, NULL, fmt, ap);
    va_end(ap);
    if (!s) return;
    CFIndex used = 0;
    CFStringGetBytes(s, CFRangeMake(0, CFStringGetLength(s)), kCFStringEncodingASCII, '?', false, (UInt8 *)t, sizeof(t) - 1, &used);
    t[used] = 0;
    a7_log("%d/%d %s", yes, level, t);
    CFRelease(s);
}
#endif

static void add_image(const struct mach_header *h, intptr_t slide)
{
    struct a7_image im;
    if (h == self_header || !a7_parse(h, slide, &im)) return;
    const char *path = NULL;
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++)
        if (_dyld_get_image_header(i) == h) { path = _dyld_get_image_name(i); break; }
    if (!path) return;

    const struct a7_swap matching = { "_IOServiceMatching", (const void *)IOServiceMatching, (void *)a7d_ServiceMatching };
    a7_rebind(&im, &matching, 1);
    if (h->filetype == MH_EXECUTE && a7_ends(path, "/wifid")) {
        const struct a7_swap s = { "_ioctl", (const void *)ioctl, (void *)wifi_ioctl };
        a7_rebind(&im, &s, 1);
#ifdef A7_WIFI_LOG
        const struct a7_swap l = { "_SCLog", NULL, (void *)wifi_sclog };
        a7_rebind(&im, &l, 1);
        wifi_logging = (volatile uint8_t *)(uintptr_t)(0x1000e6398 + slide);
#endif
        a7_log("wifi: requests go through a7_wifi.h");
    }
    if (a7_ends(path, "/IOSurface.framework/IOSurface")) {
        const struct a7_swap s[] = {
            { "_IOConnectCallMethod", (const void *)IOConnectCallMethod, (void *)a7s_CallMethod },
            { "_IOConnectCallAsyncMethod", (const void *)IOConnectCallAsyncMethod, (void *)a7s_CallAsyncMethod },
            { "_IOServiceOpen", (const void *)IOServiceOpen, (void *)a7s_ServiceOpen },
        };
        a7_orig_IOSurfaceGetID = (uint32_t (*)(void *))a7_lookup(&im, "_IOSurfaceGetID");
        a7_orig_IOSurfaceClientLookup = (uint32_t (*)(uint32_t))a7_lookup(&im, "_IOSurfaceClientLookup");
        a7_rebind(&im, s, 3);
        unsigned m = 0;
        for (unsigned i = 0; i < a7_getter_count && m < 32; i++) {
            void *o = a7_lookup(&im, a7_getters[i].name);
            if (!o) continue;
            *a7_getters[i].original = o;
            getters[m].name = a7_getters[i].name;
            getters[m].orig = o;
            getters[m].repl = a7_getters[i].replacement;
            m++;
        }
        __atomic_store_n(&ngetters, m, __ATOMIC_RELEASE);
        /* the images that were here before IOSurface */
        for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
            struct a7_image other;
            const struct mach_header *o = _dyld_get_image_header(i);
            if (o && o != h && o != self_header && a7_parse(o, _dyld_get_image_vmaddr_slide(i), &other))
                a7_rebind(&other, getters, m);
        }
        return;
    }
    if (a7_ends(path, "/IOMobileFramebuffer.framework/IOMobileFramebuffer")) {
        const struct a7_swap s[] = {
            { "_IOConnectCallScalarMethod", (const void *)IOConnectCallScalarMethod, (void *)a7d_CallScalarMethod },
            { "_IOConnectCallStructMethod", (const void *)IOConnectCallStructMethod, (void *)a7d_CallStructMethod },
            { "_IOConnectSetNotificationPort", (const void *)IOConnectSetNotificationPort, (void *)a7d_SetNotificationPort },
        };
        a7_rebind(&im, s, 3);
    }
    unsigned m = __atomic_load_n(&ngetters, __ATOMIC_ACQUIRE);
    if (m) a7_rebind(&im, getters, m);
}

__attribute__((constructor)) static void a7_start(void)
{
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const struct mach_header *h = _dyld_get_image_header(i);
        struct a7_image im;
        if (!a7_parse(h, _dyld_get_image_vmaddr_slide(i), &im)) continue;
        const uint8_t *p = (const uint8_t *)(im.mh + 1);
        for (uint32_t k = 0; k < im.mh->ncmds; k++) {
            const struct load_command *c = (const void *)p;
            if (c->cmd == LC_ID_DYLIB) {
                const struct dylib_command *d = (const void *)c;
                if (!strcmp((const char *)c + d->dylib.name.offset, "/usr/lib/asoft7/slot8")) self_header = h;
            }
            p += c->cmdsize;
        }
    }
    _dyld_register_func_for_add_image(add_image);   /* also runs for the images already loaded */
}
