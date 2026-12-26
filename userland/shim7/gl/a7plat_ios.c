/* a7engine on the device: IOSurface, blocks and queues, the display's swap signal, and the three gfx* pointers
 * of OpenGLES that lead to our share groups. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <Block.h>
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>
#include "a7engine.h"
#include "../a7_rebind.h"

/* IOSurface.framework of iOS 7 (the SDK's headers are today's, so declared here) */
typedef struct __IOSurface *IOSurfaceRef;
extern IOSurfaceRef IOSurfaceLookup(uint32_t id);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);
extern void *IOSurfaceGetBaseAddress(IOSurfaceRef);
extern void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef, size_t);
extern size_t IOSurfaceGetWidth(IOSurfaceRef), IOSurfaceGetHeight(IOSurfaceRef), IOSurfaceGetBytesPerRow(IOSurfaceRef);
extern size_t IOSurfaceGetPlaneCount(IOSurfaceRef);
extern size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef, size_t), IOSurfaceGetHeightOfPlane(IOSurfaceRef, size_t);
extern size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef, size_t);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);

void a7p_log(const char *line)
{
    /* the console, as liba7 does: iOS 7's syslog waits for syslogd */
    char out[400];
    int n = snprintf(out, sizeof(out), "a7gl: %s[%d]: %s\n", getprogname(), getpid(), line);
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (n > (int)sizeof(out) - 1) n = sizeof(out) - 1;
    write(fd >= 0 ? fd : 2, out, n);
    if (fd >= 0) close(fd);
}

void a7p_keep_loaded(void)
{
    Dl_info me;
    if (dladdr((const void *)a7p_keep_loaded, &me) && me.dli_fname) dlopen(me.dli_fname, RTLD_LAZY | RTLD_LOCAL);
}
void *a7p_surface_lookup(uint32_t id) { return (void *)IOSurfaceLookup(id); }
void a7p_surface_retain(void *s) { CFRetain((CFTypeRef)s); }
void a7p_surface_release(void *s) { CFRelease((CFTypeRef)s); }
int a7p_surface_plane(void *ref, uint32_t plane, struct a7_plane *p)
{
    IOSurfaceRef s = ref;
    size_t n = IOSurfaceGetPlaneCount(s);
    memset(p, 0, sizeof(*p));
    if (plane && plane >= n) return -1;
    p->base = IOSurfaceGetBaseAddress(s);
    p->id = IOSurfaceGetID(s);
    p->fourcc = IOSurfaceGetPixelFormat(s);
    p->planes = (uint32_t)n;
    if (n) {
        p->offset = (uint32_t)((char *)IOSurfaceGetBaseAddressOfPlane(s, plane) - (char *)p->base);
        p->width = (uint32_t)IOSurfaceGetWidthOfPlane(s, plane);
        p->height = (uint32_t)IOSurfaceGetHeightOfPlane(s, plane);
        p->bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(s, plane);
    } else {
        p->width = (uint32_t)IOSurfaceGetWidth(s);
        p->height = (uint32_t)IOSurfaceGetHeight(s);
        p->bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(s);
    }
    return p->base ? 0 : -1;
}

void *a7p_block_copy(void *block) { return _Block_copy(block); }
void a7p_block_dispatch(void *queue, void *block)
{
    dispatch_async(queue ? (dispatch_queue_t)queue : dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
                   (dispatch_block_t)block);
    _Block_release(block);                          /* dispatch_async holds its own copy */
}
void a7p_queue_retain(void *q) { dispatch_retain((dispatch_queue_t)q); }
void a7p_queue_release(void *q) { dispatch_release((dispatch_queue_t)q); }

void a7p_swap_signal(uint32_t swap, uint32_t arg)
{
    static int (*get)(void **), (*signal)(void *, uint32_t, uint32_t);
    static void *display;
    if (!display) {
        void *h = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer", RTLD_LAZY);
        if (h) { get = dlsym(h, "IOMobileFramebufferGetMainDisplay"); signal = dlsym(h, "IOMobileFramebufferSwapSignal"); }
        if (!get || !signal || get(&display)) { display = NULL; a7p_log("no display for the swap signal"); return; }
    }
    int r = signal(display, swap, arg);
    static int told;
    if (r && !told) { told = 1; a7p_log("swap signal failed"); }
}

/* -[EAGLSharegroup loadGLIPlugin:] and -dealloc take share groups from libGFXShared, which has no device
 * without Apple's engine: point OpenGLES's slots at ours. */
__attribute__((constructor)) static void a7_engine_start(void)
{
    static const struct a7_swap sw[] = {
        { "_gfxCreateSharedState", 0, (void *)a7_gfxCreateSharedState },
        { "_gfxRetainSharedStateAndHash", 0, (void *)a7_gfxRetainSharedStateAndHash },
        { "_gfxReleaseSharedStateAndHash", 0, (void *)a7_gfxReleaseSharedStateAndHash },
    };
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const char *path = _dyld_get_image_name(i);
        struct a7_image im;
        if (path && a7_ends(path, "/OpenGLES.framework/OpenGLES") &&
            a7_parse(_dyld_get_image_header(i), _dyld_get_image_vmaddr_slide(i), &im))
            a7_rebind(&im, sw, 3);
    }
}
