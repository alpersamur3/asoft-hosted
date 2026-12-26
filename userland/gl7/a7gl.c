/*
 * a7gl over Mesa: a minimal gallium "frontend" (no EGL, no DRI). The GL state tracker's st_api_* makes contexts
 * on a pipe_screen (zink or softpipe); surfaces become GL images through OES_EGL_image with our own image handles.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#include "a7gl.h"

#include "c11/threads.h"
#include "frontend/api.h"
#include "frontend/sw_winsys.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_formats.h"
#include "util/u_inlines.h"

#include "main/mtypes.h"
#include "main/errors.h"
#include "glapi/glapi/glapi.h"
#include "state_tracker/st_context.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "sp_public.h"
#ifdef A7GL_ZINK
#include "zink_public.h"
#endif

struct a7ctx {
    struct st_context *st;
    int api;
};

/* The "EGLImage" of one a7gl_bind_surface_* call; lives on the caller's stack for that call only. */
struct a7image {
    uint32_t magic;
    struct pipe_resource *res;
    enum pipe_format format;
    GLenum internalformat;
};
#define A7IMAGE_MAGIC 0xa7617e00u

static once_flag init_once = ONCE_FLAG_INIT;
static int init_result = -1;
static struct pipe_frontend_screen fscreen;
static struct pipe_screen *screen;
static int is_gpu;
static char description[256] = "a7gl: not initialised";
static _Thread_local a7ctx *current;

/* ---- softpipe's window system: a display target is the caller's memory ------------------------------------- */

struct a7dt {
    void *map;
    unsigned stride;
};

static bool
a7ws_format_supported(struct sw_winsys *ws, unsigned usage, enum pipe_format format)
{
    return true;
}

static struct sw_displaytarget *
a7ws_create(struct sw_winsys *ws, unsigned usage, enum pipe_format format, unsigned width, unsigned height,
            unsigned alignment, const void *front_private, unsigned *stride)
{
    return NULL;
}

/* The pointer travels in whandle->modifier (nothing else of the handle is used by softpipe). */
static struct sw_displaytarget *
a7ws_from_handle(struct sw_winsys *ws, const struct pipe_resource *templ, struct winsys_handle *whandle,
                 unsigned *stride)
{
    struct a7dt *dt = calloc(1, sizeof(*dt));
    if (!dt)
        return NULL;
    dt->map = (void *)(uintptr_t)whandle->modifier;
    dt->stride = whandle->stride;
    *stride = whandle->stride;
    return (struct sw_displaytarget *)dt;
}

static bool
a7ws_get_handle(struct sw_winsys *ws, struct sw_displaytarget *dt, struct winsys_handle *whandle)
{
    return false;
}

static void *
a7ws_map(struct sw_winsys *ws, struct sw_displaytarget *dt, unsigned flags)
{
    return ((struct a7dt *)dt)->map;
}

static void
a7ws_unmap(struct sw_winsys *ws, struct sw_displaytarget *dt)
{
}

static void
a7ws_display(struct sw_winsys *ws, struct sw_displaytarget *dt, void *ctx, unsigned nboxes, struct pipe_box *box)
{
}

static void
a7ws_dt_destroy(struct sw_winsys *ws, struct sw_displaytarget *dt)
{
    free(dt);
}

static void
a7ws_destroy(struct sw_winsys *ws)
{
}

static struct sw_winsys a7winsys = {
    .destroy = a7ws_destroy,
    .is_displaytarget_format_supported = a7ws_format_supported,
    .displaytarget_create = a7ws_create,
    .displaytarget_from_handle = a7ws_from_handle,
    .displaytarget_get_handle = a7ws_get_handle,
    .displaytarget_map = a7ws_map,
    .displaytarget_unmap = a7ws_unmap,
    .displaytarget_display = a7ws_display,
    .displaytarget_destroy = a7ws_dt_destroy,
};

/* ---- frontend screen --------------------------------------------------------------------------------------- */

static bool
a7_validate_egl_image(struct pipe_frontend_screen *fs, void *image)
{
    return image && ((struct a7image *)image)->magic == A7IMAGE_MAGIC;
}

static bool
a7_get_egl_image(struct pipe_frontend_screen *fs, void *image, struct st_egl_image *out)
{
    struct a7image *img = image;
    if (!a7_validate_egl_image(fs, image))
        return false;
    pipe_resource_reference(&out->texture, img->res);
    out->format = img->format;
    out->internalformat = img->internalformat;
    return true;
}

static int
a7_get_param(struct pipe_frontend_screen *fs, enum st_manager_param param)
{
    return 0;
}

/* "soft", "gpu" or "" from the environment, then from the boot-args. */
static const char *
forced_driver(void)
{
    static char value[8];
    const char *v = getenv("ASOFT7_GL");
#ifdef __APPLE__
    static char args[1024];
    size_t len = sizeof(args) - 1;
    if (!v && sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
        const char *p = strstr(args, "ASOFT7_GL=");
        if (p)
            v = p + strlen("ASOFT7_GL=");
    }
#endif
    if (!v)
        return "";
    size_t n = strcspn(v, " \t\n");
    if (n >= sizeof(value))
        n = sizeof(value) - 1;
    memcpy(value, v, n);
    value[n] = 0;
    return value;
}

static void
init(void)
{
    const char *force = forced_driver();
#ifdef A7GL_ZINK
    if (strcmp(force, "soft")) {
        screen = zink_create_screen(&a7winsys, NULL);
        is_gpu = screen != NULL;
        if (!screen)
            fprintf(stderr, "a7gl: no zink screen%s\n", strcmp(force, "gpu") ? ", using softpipe" : "");
    }
#endif
    if (!screen) {
        if (!strcmp(force, "gpu"))
            return;
        screen = softpipe_create_screen(&a7winsys);
    }
    if (!screen)
        return;
    fscreen.screen = screen;
    fscreen.get_egl_image = a7_get_egl_image;
    fscreen.validate_egl_image = a7_validate_egl_image;
    fscreen.get_param = a7_get_param;
    snprintf(description, sizeof(description), "%s (%s)", is_gpu ? "zink" : "softpipe", screen->get_name(screen));
    init_result = 0;
}

int
a7gl_init(void)
{
    call_once(&init_once, init);
    return init_result;
}

const char *
a7gl_describe(void)
{
    return description;
}

/* ---- contexts ---------------------------------------------------------------------------------------------- */

a7ctx *
a7gl_context_create(int api, a7ctx *share)
{
    if (a7gl_init() || api < 1 || api > 3)
        return NULL;

    struct st_context_attribs attribs;
    memset(&attribs, 0, sizeof(attribs));
    attribs.profile = api == 1 ? API_OPENGLES : API_OPENGLES2;
    attribs.major = api;
    attribs.minor = api == 1 ? 1 : 0;
    /* no visual: no default framebuffer */

    enum st_context_error error = ST_CONTEXT_SUCCESS;
    a7ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;
    ctx->api = api;
    ctx->st = st_api_create_context(&fscreen, &attribs, &error, share ? share->st : NULL);
    if (!ctx->st) {
        fprintf(stderr, "a7gl: no ES%d context (error %d)\n", api, (int)error);
        free(ctx);
        return NULL;
    }
    return ctx;
}

void
a7gl_context_destroy(a7ctx *ctx)
{
    if (!ctx)
        return;
    if (current == ctx)
        a7gl_make_current(NULL);
    st_destroy_context(ctx->st);
    free(ctx);
}

int
a7gl_make_current(a7ctx *ctx)
{
    if (!st_api_make_current(ctx ? ctx->st : NULL, NULL, NULL) && ctx)
        return -1;
    current = ctx;
    return 0;
}

void *
a7gl_get_proc(const char *glname)
{
    return glname ? (void *)_mesa_glapi_get_proc_address(glname) : NULL;
}

/* ---- surfaces ---------------------------------------------------------------------------------------------- */

static bool
surface_format(uint32_t fourcc, enum pipe_format *format, GLenum *internalformat)
{
    switch (fourcc) {
    case A7GL_BGRA:
        *format = PIPE_FORMAT_B8G8R8A8_UNORM;
        *internalformat = GL_RGBA;
        return true;
    case A7GL_RGBA:
        *format = PIPE_FORMAT_R8G8B8A8_UNORM;
        *internalformat = GL_RGBA;
        return true;
    case A7GL_L565:
        *format = PIPE_FORMAT_B5G6R5_UNORM;
        *internalformat = GL_RGB;
        return true;
    case A7GL_L008:
        *format = PIPE_FORMAT_L8_UNORM;
        *internalformat = GL_LUMINANCE;
        return true;
    case A7GL_R008:
        *format = PIPE_FORMAT_R8_UNORM;
        *internalformat = GL_RED_EXT;
        return true;
    case A7GL_LA08:
        *format = PIPE_FORMAT_L8A8_UNORM;
        *internalformat = GL_LUMINANCE_ALPHA;
        return true;
    case A7GL_RG08:
        *format = PIPE_FORMAT_R8G8_UNORM;
        *internalformat = GL_RG_EXT;
        return true;
    default:
        return false;
    }
}

static struct pipe_resource *
surface_resource(const a7surface *s, enum pipe_format format)
{
    uint8_t *memory = (uint8_t *)s->base + s->offset;
    struct pipe_resource templ;
    memset(&templ, 0, sizeof(templ));
    templ.target = PIPE_TEXTURE_2D;
    templ.format = format;
    templ.width0 = s->width;
    templ.height0 = s->height;
    templ.depth0 = 1;
    templ.array_size = 1;
    templ.usage = PIPE_USAGE_DEFAULT;
    templ.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR;
    if (screen->is_format_supported(screen, format, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_RENDER_TARGET))
        templ.bind |= PIPE_BIND_RENDER_TARGET;

#ifdef A7GL_ZINK
    if (is_gpu) {
        if (((uintptr_t)memory | s->bytes_per_row) & 63)
            return NULL;
        return zink_resource_from_user_memory_stride(screen, &templ, memory, s->bytes_per_row);
    }
#endif
    templ.bind |= PIPE_BIND_SHARED;
    struct winsys_handle handle;
    memset(&handle, 0, sizeof(handle));
    handle.stride = s->bytes_per_row;
    handle.modifier = (uint64_t)(uintptr_t)memory;
    return screen->resource_from_handle(screen, &templ, &handle, 0);
}

static int
bind_surface(a7ctx *ctx, unsigned target, int renderbuffer, const a7surface *s)
{
    struct a7image img = { .magic = A7IMAGE_MAGIC };
    if (!ctx || ctx != current || !s || !s->base || !s->width || !s->height ||
        !surface_format(s->fourcc, &img.format, &img.internalformat) ||
        s->bytes_per_row < util_format_get_stride(img.format, s->width))
        return -1;

    void(GL_APIENTRY *get_integer)(GLenum, GLint *) = a7gl_get_proc("glGetIntegerv");
    GLint max_size = 0;
    get_integer(GL_MAX_TEXTURE_SIZE, &max_size);
    if (s->width > (uint32_t)max_size || s->height > (uint32_t)max_size)
        return -1;

    img.res = surface_resource(s, img.format);
    if (!img.res)
        return -1;

    /* Mesa's own error flag tells whether the image was taken; a GL error of the caller that is still pending would be
     * indistinguishable, so it is kept aside. */
    struct gl_context *gl = ctx->st->ctx;
    GLenum pending = gl->ErrorValue;
    gl->ErrorValue = GL_NO_ERROR;
    if (renderbuffer) {
        PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC storage =
            a7gl_get_proc("glEGLImageTargetRenderbufferStorageOES");
        storage(GL_RENDERBUFFER, &img);
    } else {
        PFNGLEGLIMAGETARGETTEXTURE2DOESPROC storage = a7gl_get_proc("glEGLImageTargetTexture2DOES");
        storage(target, &img);
    }
    int result = gl->ErrorValue == GL_NO_ERROR ? 0 : -1;
    gl->ErrorValue = pending;
    img.magic = 0;
    pipe_resource_reference(&img.res, NULL);
    return result;
}

int
a7gl_bind_surface_texture(a7ctx *ctx, unsigned target, const a7surface *s)
{
    return bind_surface(ctx, target, 0, s);
}

int
a7gl_bind_surface_renderbuffer(a7ctx *ctx, const a7surface *s)
{
    return bind_surface(ctx, GL_RENDERBUFFER, 1, s);
}

int
a7gl_flush(a7ctx *ctx, int wait)
{
    if (!ctx || ctx != current)
        return -1;
    struct pipe_fence_handle *fence = NULL;
    st_context_flush(ctx->st, wait ? ST_FLUSH_WAIT : 0, wait ? &fence : NULL, NULL, NULL);
    return 0;
}
