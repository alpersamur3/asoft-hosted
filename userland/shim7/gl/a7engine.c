/* a7engine: stands where iOS 7's GLEngine.bundle stands, on top of a7gl (Mesa). OpenGLES.framework dlopens it,
 * dlsyms the gli* names and calls GL through the two tables filled at context creation. Each fact about the
 * caller names the function of the iOS 7 cache it was read from. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include "a7engine.h"

#define ERR_OK            0
#define ERR_BAD_ATTRIBUTE 10004   /* CGLError numbering, which GLEngine uses (0x2714 in _gliSetInteger) */
#define ERR_BAD_VALUE     10008   /* 0x2718 */
#define ERR_BAD_ALLOC     10016

static void say(const char *fmt, ...)
{
    char line[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    a7p_log(line);
}
#define ONCE(...) do { static int told; if (!told) { told = 1; say(__VA_ARGS__); } } while (0)

/* ---- the GL functions the engine itself needs ---- */
#define GLF(X) \
    X(const GLubyte *, GetString, (GLenum)) X(const GLubyte *, GetStringi, (GLenum, GLuint)) \
    X(GLenum, GetError, (void)) X(void, GetIntegerv, (GLenum, GLint *)) X(void, Flush, (void)) \
    X(void, GenFramebuffers, (GLsizei, GLuint *)) X(void, BindFramebuffer, (GLenum, GLuint)) \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) X(GLenum, CheckFramebufferStatus, (GLenum)) \
    X(void, GenRenderbuffers, (GLsizei, GLuint *)) X(void, BindRenderbuffer, (GLenum, GLuint)) \
    X(void, RenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) X(void, DeleteRenderbuffers, (GLsizei, const GLuint *)) \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, DeleteTextures, (GLsizei, const GLuint *)) X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *)) X(GLboolean, IsProgram, (GLuint)) X(void, DeleteProgram, (GLuint)) \
    X(void, DeleteShader, (GLuint)) X(GLsync, FenceSync, (GLenum, GLbitfield)) X(void, DeleteSync, (GLsync)) \
    X(GLenum, ClientWaitSync, (GLsync, GLbitfield, GLuint64)) \
    X(void, GetFramebufferAttachmentParameteriv, (GLenum, GLenum, GLenum, GLint *)) \
    X(void, GetRenderbufferParameteriv, (GLenum, GLenum, GLint *)) \
    X(void, PixelStorei, (GLenum, GLint)) \
    X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))
#define X(r, n, a) static r (*gl##n##_) a;
GLF(X)
#undef X

static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_key_t current_key;
static int ready;
static void init(void)
{
    pthread_key_create(&current_key, NULL);
    if (a7gl_init()) { say("a7gl_init failed"); return; }
#define X(r, n, a) gl##n##_ = a7gl_get_proc("gl" #n); if (!gl##n##_) say("Mesa has no gl" #n);
    GLF(X)
#undef X
    ready = 1;
    say("GL engine: %s", a7gl_describe());
}

/* ---- share groups: -[EAGLSharegroup loadGLIPlugin:] takes one from gfxCreateSharedState and hands it to
 * every context of the group. ---- */
struct binding { uint32_t kind, name; int drawn; void *surface; struct binding *next; };   /* what keeps an IOSurface alive */
struct fence { unsigned id; GLsync sync; struct fence *next; };
struct share {
    int refs;
    a7ctx *root;                 /* holds the objects while contexts come and go */
    int api;
    pthread_mutex_t lock;
    struct binding *bindings;
    struct fence *fences;
    unsigned next_fence;
};

void *a7_gfxCreateSharedState(const uint32_t *renderer, int count, void *compute)
{
    struct share *s = calloc(1, sizeof(*s));
    if (s) { s->refs = 1; pthread_mutex_init(&s->lock, NULL); }
    return s;
}
void *a7_gfxRetainSharedStateAndHash(void *shared, void *hash)
{
    if (shared) __atomic_add_fetch(&((struct share *)shared)->refs, 1, __ATOMIC_RELAXED);
    return shared;
}
void a7_gfxReleaseSharedStateAndHash(void *shared, void *hash)
{
    struct share *s = shared;
    if (!s || __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
    while (s->bindings) {
        struct binding *b = s->bindings;
        s->bindings = b->next; a7p_surface_release(b->surface); free(b);
    }
    while (s->fences) { struct fence *f = s->fences; s->fences = f->next; free(f); }   /* syncs die with root */
    if (s->root) a7gl_context_destroy(s->root);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

/* kind: GL_RENDERBUFFER or GL_TEXTURE. surface NULL drops. Takes over one reference. */
static void bind_record(struct share *s, uint32_t kind, uint32_t name, void *surface)
{
    pthread_mutex_lock(&s->lock);
    struct binding **p = &s->bindings;
    while (*p && ((*p)->kind != kind || (*p)->name != name)) p = &(*p)->next;
    struct binding *b = *p;
    if (b) {
        a7p_surface_release(b->surface);
        if (surface) { b->surface = surface; b->drawn = 0; }
        else { *p = b->next; free(b); }
    } else if (surface) {
        if ((b = calloc(1, sizeof(*b)))) {
            b->kind = kind; b->name = name; b->surface = surface; b->next = s->bindings; s->bindings = b;
        } else a7p_surface_release(surface);
    }
    pthread_mutex_unlock(&s->lock);
}

/* Whether a surface's texture has been a render target; mark: it is one now. */
static int bind_drawn(struct share *s, uint32_t kind, uint32_t name, int mark)
{
    int drawn = 0;
    pthread_mutex_lock(&s->lock);
    for (struct binding *b = s->bindings; b; b = b->next)
        if (b->kind == kind && b->name == name) { drawn = b->drawn |= mark; break; }
    pthread_mutex_unlock(&s->lock);
    return drawn;
}

/* ---- contexts ---- */
struct a7g {
    uintptr_t serial;            /* what this thread's key holds while the context is current on it */
    int api;
    a7ctx *a7, *blit;            /* blit: an ES3 context in the same share group, for presenting */
    struct share *share;
    struct a7_window *window;    /* the CAEAGLLayer's */
    GLuint drawable;             /* the app's renderbuffer that window shows */
    int width, height;
    int writes_surfaces;         /* a surface may be a render target: glFlush must wait for the GPU */
    void *queue;                 /* setBlockFence: */
    int linked_os;
    char *extensions;
    char version[64];
};
static uintptr_t next_serial = 1;

long a7_noop(void) { return 0; }

void a7_use(struct a7g *g)
{
    if (pthread_getspecific(current_key) == (void *)g->serial) return;
    if (a7gl_make_current(g->a7)) { ONCE("make current failed"); return; }
    pthread_setspecific(current_key, (void *)g->serial);
}
static void use_blit(struct a7g *g)
{
    a7gl_make_current(g->blit);
    pthread_setspecific(current_key, NULL);
}

static void log_missing(unsigned index, const char *name) { say("table %u: Mesa has no %s", index, name); }

int gliCreateContextWithShared(struct a7g **out, const void *pf, void *shared, void **front, void **back, uint32_t flags)
{
    struct share *s = shared;
    int api = flags & 0x40 ? 3 : flags & 0x20 ? 2 : flags & 0x10 ? 1 : 0;   /* -[EAGLContext initWithAPI:properties:] */
    pthread_once(&once, init);
    if (!ready || !out || !s || !api || !front) return ERR_BAD_VALUE;
    struct a7g *g = calloc(1, sizeof(*g));
    if (!g) return ERR_BAD_ALLOC;
    pthread_mutex_lock(&s->lock);
    if (!s->root) { s->root = a7gl_context_create(api, NULL); s->api = api; }
    pthread_mutex_unlock(&s->lock);
    g->api = api;
    g->a7 = s->root ? a7gl_context_create(api, s->root) : NULL;
    if (!g->a7) { free(g); return ERR_BAD_ALLOC; }
    g->share = a7_gfxRetainSharedStateAndHash(s, NULL);
    g->serial = __atomic_fetch_add(&next_serial, 1, __ATOMIC_RELAXED);
    static int told;
    a7_fill_table(front, told ? NULL : log_missing);
    told = 1;
    if (back) memcpy(back, front, A7_TABLE_ENTRIES * sizeof(void *));
    *out = g;
    return ERR_OK;
}
int gliCreateContext(struct a7g **out, const void *pf, void *shared, void **front, void **back, uint32_t flags)
{
    return gliCreateContextWithShared(out, pf, shared, front, back, flags);
}

static void detach(struct a7g *g)
{
    if (g->window) g->window->detach(g->window);
    g->window = NULL; g->drawable = 0;
}

int gliDestroyContext(struct a7g *g)
{
    if (!g) return ERR_BAD_VALUE;
    detach(g);
    a7gl_make_current(NULL);
    pthread_setspecific(current_key, NULL);
    if (g->blit) a7gl_context_destroy(g->blit);
    a7gl_context_destroy(g->a7);
    a7_gfxReleaseSharedStateAndHash(g->share, NULL);
    if (g->queue) a7p_queue_release(g->queue);
    free(g->extensions);
    free(g);
    return ERR_OK;
}

/* ---- IOSurfaces as texture and renderbuffer storage ---- */
/* -[EAGLContext texImageIOSurface:...]: {surface id, target, internalFormat, width, height, format, type,
 * plane, flags}. The layout in memory follows from what the caller says it uploads (format, type). */
static uint32_t layout_of(uint32_t format, uint32_t type, uint32_t surface_fourcc)
{
    switch (format) {
    case GL_BGRA_EXT:
        return type == 0x8367 /* UNSIGNED_INT_8_8_8_8_REV */ || type == GL_UNSIGNED_BYTE ? A7GL_BGRA : 0;
    case GL_RGBA:
        if (type != GL_UNSIGNED_BYTE && type != 0x8367) return 0;
        return surface_fourcc == A7GL_BGRA ? A7GL_BGRA : A7GL_RGBA;
    case GL_RGB:             return type == GL_UNSIGNED_SHORT_5_6_5 ? A7GL_L565 : 0;
    case GL_LUMINANCE:       return type == GL_UNSIGNED_BYTE ? A7GL_L008 : 0;
    case GL_LUMINANCE_ALPHA: return type == GL_UNSIGNED_BYTE ? A7GL_LA08 : 0;
    case GL_RED_EXT:         return type == GL_UNSIGNED_BYTE ? A7GL_R008 : 0;
    case GL_RG_EXT:          return type == GL_UNSIGNED_BYTE ? A7GL_RG08 : 0;
    }
    return 0;
}

static int surface_of(const struct a7_plane *p, uint32_t width, uint32_t height, uint32_t fourcc, a7surface *out, void *ref)
{
    if (!width || !height || width > p->width || height > p->height) return -1;
    memset(out, 0, sizeof(*out));
    out->base = p->base; out->surface_id = p->id; out->offset = p->offset; out->bytes_per_row = p->bytes_per_row;
    out->width = width; out->height = height; out->fourcc = fourcc; out->iosurface = ref;
    return 0;
}

static void upload(struct a7g *g, int sub, unsigned target, int level, int internal, int w, int h, unsigned format, unsigned type,
                   const void *data, int bytes);
static void copy_of_surface(struct a7g *g, const struct a7_plane *p, uint32_t fourcc, uint32_t format, uint32_t type, uint32_t w, uint32_t h)
{
    if (fourcc == A7GL_BGRA) format = GL_BGRA_EXT;
    if (type == 0x8367) type = GL_UNSIGNED_BYTE;
    upload(g, 0, GL_TEXTURE_2D, 0, (int)format, (int)w, (int)h, format, type, (const char *)p->base + p->offset, (int)p->bytes_per_row);
}
static int tex_image_surface(struct a7g *g, const uint32_t *v)
{
    uint32_t target = v[1], width = v[3], height = v[4], format = v[5], type = v[6], plane = v[7];
    struct a7_plane p;
    a7surface s;
    a7_use(g);
    void *ref = a7p_surface_lookup(v[0]);
    if (!ref) { say("IOSurface %u not found", v[0]); return ERR_BAD_VALUE; }
    uint32_t fourcc = a7p_surface_plane(ref, plane, &p) ? 0 : layout_of(format, type, p.fourcc);
    if (!fourcc || surface_of(&p, width, height, fourcc, &s, ref)) {
        say("IOSurface %u: unsupported format 0x%x type 0x%x %ux%u plane %u", v[0], format, type, width, height, plane);
        a7p_surface_release(ref);
        return ERR_BAD_VALUE;
    }
    GLint name = 0;
    int r;
    uint32_t kind;
    if (target == GL_RENDERBUFFER) {
        kind = GL_RENDERBUFFER;
        glGetIntegerv_(GL_RENDERBUFFER_BINDING, &name);
        r = name ? a7gl_bind_surface_renderbuffer(g->a7, &s) : -1;
    } else {
        kind = GL_TEXTURE;
        if (target == 0x84F5) { ONCE("rectangle texture target treated as 2D"); target = GL_TEXTURE_2D; }
        glGetIntegerv_(target == GL_TEXTURE_EXTERNAL_OES ? GL_TEXTURE_BINDING_EXTERNAL_OES : GL_TEXTURE_BINDING_2D, &name);
        r = a7gl_bind_surface_texture(g->a7, target, &s);
    }
    if (r && target == GL_TEXTURE_2D && name && p.base) {
        /* rows or a start the GPU cannot take (memory of an application, wrapped): what is in it now, as a copy */
        ONCE("IOSurface %u is copied (%ux%u, base %p, stride %u, offset %u)", v[0], width, height, p.base, p.bytes_per_row, p.offset);
        copy_of_surface(g, &p, fourcc, format, type, width, height);
        a7p_surface_release(ref);
        return ERR_OK;
    }
    if (r) {
        say("IOSurface %u cannot be used in place (%ux%u of %ux%u, %08x as %08x, base %p, stride %u, offset %u)", v[0], width, height,
            p.width, p.height, p.fourcc, fourcc, p.base, p.bytes_per_row, p.offset);
        a7p_surface_release(ref);
        return ERR_BAD_VALUE;
    }
    bind_record(g->share, kind, (uint32_t)name, ref);
    g->writes_surfaces = 1;
    return ERR_OK;
}

/* ---- the CAEAGLLayer drawable ----
 * The app's renderbuffer keeps ordinary storage, so it stays the same object from frame to frame and a retained
 * backing keeps its contents. Presenting copies it into the layer's next IOSurface, upside down: GLEngine renders
 * layer surfaces inverted (_gliBindViewES sets 0x399 {0x8d41, invert}), memory row 0 is the top of the picture. */
static int window_create_buffer(void) { return 1; }                        /* _eagl_create_buffer */
static void window_destroy_buffer(void *renderbuffer, void *surface) {}     /* we keep nothing per surface */
static uint32_t window_preflight(void *renderbuffer, uint32_t w, uint32_t h, uint32_t flags)
{
    return 0;      /* _eagl_preflight_properties: no inversion by the display and no rotation offered */
}

int gliBindViewES(struct a7g *g, void *window, int retained, uint32_t internalformat)
{
    struct a7_window *w = window;
    if (!g) return 0;
    a7_use(g);
    if (g->window != w) detach(g);
    if (!w) return 1;
    if (!g->window) {
        const void *callbacks[4] = { g, (const void *)window_create_buffer, (const void *)window_destroy_buffer,
                                     (const void *)window_preflight };
        uint32_t fourcc = internalformat == GL_RGB565 ? A7GL_L565 : A7GL_BGRA;   /* _gliBindViewES: w14 / w15 */
        if (!w->create(w, fourcc, callbacks)) { say("layer: attach refused"); return 0; }
        g->window = w;
    }
    uint32_t flags = w->version >= 2 ? w->flags(w) & ~8u : 0;
    if (flags & 7) ONCE("layer asks for a rotated or mirrored surface (flags 0x%x): not done", flags);
    void *surface = w->surface(w);
    struct a7_plane p;
    GLint rb = 0;
    glGetIntegerv_(GL_RENDERBUFFER_BINDING, &rb);
    if (!surface || a7p_surface_plane(surface, 0, &p) || !rb) {
        say("layer: no surface or no renderbuffer bound");
        detach(g);
        return 0;
    }
    if (internalformat == 0x8c43) ONCE("sRGB drawable: stored as sRGB, presented through a linear surface");
    glRenderbufferStorage_(GL_RENDERBUFFER, internalformat == GL_RGB565 ? GL_RGB565 :
                           internalformat == 0x8c43 ? 0x8c43 : GL_RGBA8, (GLsizei)p.width, (GLsizei)p.height);
    g->drawable = (GLuint)rb; g->width = (int)p.width; g->height = (int)p.height;
    return 1;
}

int gliPresentViewES(struct a7g *g)
{
    if (!g || !g->window || !g->drawable) return 0;
    struct a7_window *w = g->window;
    void *surface = w->surface(w);                  /* native_window_begin_iosurface: the buffer in progress */
    struct a7_plane p;
    a7surface s;
    if (!surface || a7p_surface_plane(surface, 0, &p) || (p.fourcc != A7GL_BGRA && p.fourcc != A7GL_L565) ||
        surface_of(&p, p.width, p.height, p.fourcc, &s, surface)) {
        ONCE("present: no usable surface");
        return 0;
    }
    a7_use(g);
    glFlush_();
    if (!g->blit && !(g->blit = a7gl_context_create(3, g->a7))) { ONCE("present: no ES3 context"); return 0; }
    use_blit(g);
    GLuint fbo[2], target;
    glGenRenderbuffers_(1, &target);
    glBindRenderbuffer_(GL_RENDERBUFFER, target);
    int ok = !a7gl_bind_surface_renderbuffer(g->blit, &s);
    if (ok) {
        void (*del)(GLsizei, const GLuint *) = a7gl_get_proc("glDeleteFramebuffers");
        glGenFramebuffers_(2, fbo);
        glBindFramebuffer_(GL_READ_FRAMEBUFFER, fbo[0]);
        glFramebufferRenderbuffer_(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->drawable);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo[1]);
        glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target);
        int cw = g->width < (int)p.width ? g->width : (int)p.width;
        int ch = g->height < (int)p.height ? g->height : (int)p.height;
        glBlitFramebuffer_(0, 0, cw, ch, 0, ch, cw, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        ok = glGetError_() == GL_NO_ERROR;
        glBindFramebuffer_(GL_FRAMEBUFFER, 0);
        del(2, fbo);
        a7gl_flush(g->blit, 1);                     /* the compositor reads the memory */
    }
    glDeleteRenderbuffers_(1, &target);
    a7_use(g);
    if (!ok) { ONCE("present: copy into the surface failed (stride %u)", p.bytes_per_row); return 0; }
    return w->present(w, 1);
}

/* ---- gliSetInteger / gliGetInteger: -[EAGLContext setParameter:to:] and OpenGLES itself ---- */
int gliSetInteger(struct a7g *g, int name, void *value)
{
    if (!g) return ERR_BAD_VALUE;
    switch (name) {
    case 0x38e:                  /* texImageIOSurface: / attachImage:toCoreSurface: */
        return value ? tex_image_surface(g, value) : ERR_BAD_VALUE;
    case 0x399:                  /* {target, invert} after 0x38e. QuartzCore and CoreVideo pass 0 */
        if (value && ((const uint32_t *)value)[1]) ONCE("inverted IOSurface binding asked for: not done");
        return ERR_OK;
    case 0x263:                  /* -[EAGLContext setBlockFence:onQueue:]: the queue, sent first */
        if (value) a7p_queue_retain(value);
        if (g->queue) a7p_queue_release(g->queue);
        g->queue = value;
        return ERR_OK;
    case 0x264: {                /* the block: run it on the queue once the GPU has finished. We wait here. */
        if (!value) return ERR_OK;
        void *block = a7p_block_copy(value);
        a7_use(g);
        a7gl_flush(g->a7, 1);
        a7p_block_dispatch(g->queue, block);
        return ERR_OK;
    }
    case 0x2c1: {                /* sendNotification:/swapNotification: {type, transaction, layer}; type 0 is the
                                  * swap: -[EAGLContext swapNotification:] does IOMobileFramebufferSwapSignal
                                  * (display, transaction, layer) itself when the engine does not take it */
        const uint32_t *v = value;
        if (!v) return ERR_BAD_VALUE;
        a7_use(g);
        a7gl_flush(g->a7, 1);
        if (v[0] == 0) a7p_swap_signal(v[1], v[2]);
        else ONCE("notification type %u ignored", v[0]);
        return ERR_OK;
    }
    case 0x2bd:                  /* gfxLinkedOSVersion, set at context creation */
        g->linked_os = value ? *(const int *)value : 0;
        return ERR_OK;
    case 0x3e3: case 0x3a1: case 0x3a0: case 0x39f:   /* set at context creation: SDK-version quirks and "ES3" */
        return ERR_OK;
    case 0x260:                  /* context priority (QuartzCore _CAEAGLContextSetPriority, CoreImage) */
        return ERR_OK;
    }
    say("gliSetInteger 0x%x unknown", name);
    return ERR_BAD_ATTRIBUTE;
}
int gliGetInteger(struct a7g *g, int name, int *value)
{
    if (name == 0xe0 && value) { *value = 0x2058; return ERR_OK; }   /* _gliGetInteger: bytes of the table */
    say("gliGetInteger 0x%x unknown", name);
    if (value) *value = 0;
    return ERR_BAD_ATTRIBUTE;
}

/* ---- the rest of the gli names ---- */
/* _eagl_dealloc, when a process's last context goes: this, then dlclose. Mesa has threads and thread-local data of its own and is not made to be
 * unloaded; the next context finds it again as it is. The reference is for a7p_keep_loaded's dlopen of ourselves. */
void gliTerminateLibrary(void)
{
    static int kept;
    if (!__atomic_exchange_n(&kept, 1, __ATOMIC_ACQ_REL)) a7p_keep_loaded();
}

int gliInitializeLibrary(void *service, const char *legacy, int count, void *unused, uint32_t flags)
{
    pthread_once(&once, init);
    return ready ? ERR_OK : ERR_BAD_ALLOC;
}
int gliGetVersion(int *major, int *minor, int *generation)     /* _eagl_init: nonzero = ok */
{
    if (major) *major = 1;
    if (minor) *minor = 0;
    if (generation) *generation = 0;
    return 1;
}
/* _eagl_init and -[EAGLSharegroup initWithAPI:]: a list; +0 next, +8 renderer id (goes to
 * gfxCreateSharedState), +0xc flags: 0x100 needed, 0x20000 for ES3. 0x38 bytes are copied. */
static struct { void *next; uint32_t renderer, flags; uint8_t rest[0x30]; } pixel_format = { 0, 1, 0x20100, { 0 } };
int gliChoosePixelFormat(void **out, const uint32_t *attribs)
{
    if (!out) return ERR_BAD_VALUE;
    *out = &pixel_format;
    return ERR_OK;
}
int gliDestroyPixelFormat(void *pf) { return ERR_OK; }
int gliQueryRendererInfo(void *out, void *mask, void *count) { return ERR_BAD_VALUE; }
int gliDestroyRendererInfo(void *info) { return ERR_OK; }
int gliAttachDrawable(struct a7g *g, void *drawable) { ONCE("gliAttachDrawable not used by EAGL"); return ERR_BAD_VALUE; }
int gliAttachDrawableWithOptions(struct a7g *g, void *drawable, void *options) { return gliAttachDrawable(g, drawable); }
int gliGetAttribute(struct a7g *g, int name, void *value) { ONCE("gliGetAttribute %d", name); return ERR_BAD_ATTRIBUTE; }
int gliSetAttribute(struct a7g *g, int name, const void *value) { ONCE("gliSetAttribute %d", name); return ERR_BAD_ATTRIBUTE; }
int gliCopyAttributes(struct a7g *dst, struct a7g *src, uint32_t mask) { return ERR_BAD_ATTRIBUTE; }
void *gliGetMemoryAnnotationList(struct a7g *g, void *count) { return NULL; }

/* ---- hand-written table entries ---- */
/* A surface that was drawn into is finished when its texture goes: QuartzCore's CoreGraphics queue
 * (CA::CG::IOSurfaceRenderer::detach_surface) ends a drawing with glBindFramebuffer(0) and glDeleteTextures alone,
 * without a glFlush, and the application then reads the surface's memory (SpringBoard's application switcher cards). */
void a7x_FramebufferTexture2D(struct a7g *g, unsigned target, unsigned attachment, unsigned textarget, unsigned name, int level)
{
    a7_use(g);
    if (name) bind_drawn(g->share, GL_TEXTURE, name, 1);
    glFramebufferTexture2D_(target, attachment, textarget, name, level);
}
void a7x_DeleteTextures(struct a7g *g, int n, const unsigned *names)
{
    a7_use(g);
    int drawn = 0;
    for (int i = 0; names && i < n; i++) if (names[i]) drawn |= bind_drawn(g->share, GL_TEXTURE, names[i], 0);
    if (drawn) a7gl_flush(g->a7, 1);
    for (int i = 0; names && i < n; i++) if (names[i]) bind_record(g->share, GL_TEXTURE, names[i], NULL);
    glDeleteTextures_(n, names);
}
void a7x_DeleteRenderbuffers(struct a7g *g, int n, const unsigned *names)
{
    a7_use(g);
    for (int i = 0; names && i < n; i++) {
        if (names[i]) bind_record(g->share, GL_RENDERBUFFER, names[i], NULL);
        if (names[i] == g->drawable) detach(g);
    }
    glDeleteRenderbuffers_(n, names);
}
void a7x_Flush(struct a7g *g)
{
    a7_use(g);
    if (g->writes_surfaces) a7gl_flush(g->a7, 1);   /* no kernel fences: whoever reads the surface next must see it */
    else glFlush_();
}

/* QuartzCore uploads an image without saying how long its rows are in memory (on the device it always wrapped such
 * an image as a surface, which can). Its calls are patched to say it: glTexImage2D in the border, which has to be 0
 * otherwise, glTexSubImage2D in xoffset with a yoffset of -1 (gen7.py). */
static int row_length(unsigned format, unsigned type, int bytes)
{
    int one = type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1 ||
              type == 0x8365 || type == 0x8366 ? 2 :                                /* BGRA 4444 and 1555, reversed */
              type == GL_UNSIGNED_INT_2_10_10_10_REV || type == 0x8367 ? 4 : 0;
    if (!one) {
        int n = format == GL_ALPHA || format == GL_LUMINANCE || format == GL_RED ? 1 :
                format == GL_LUMINANCE_ALPHA || format == GL_RG ? 2 : format == GL_RGB ? 3 : 4;
        one = n * (type == GL_FLOAT ? 4 : type == GL_HALF_FLOAT || type == 0x8D61 || type == GL_UNSIGNED_SHORT ? 2 : 1);
    }
    if (bytes % one) ONCE("rows of %d bytes with pixels of %d", bytes, one);
    return bytes / one;
}
/* The upload itself: @bytes from row to row (0: as the application's pixel store says). OpenGL ES 1 has no row length:
 * the rows go through a copy without the gaps there. */
static void upload(struct a7g *g, int sub, unsigned target, int level, int internal, int w, int h, unsigned format, unsigned type,
                   const void *data, int bytes)
{
    GLint length = 0, align = 4;
    void *packed = NULL;
    if (bytes && data) {
        int one = row_length(format, type, 1 << 20) ? (1 << 20) / row_length(format, type, 1 << 20) : 1;
        glGetIntegerv_(GL_UNPACK_ALIGNMENT, &align);
        if (g->api != 1) {
            glGetIntegerv_(GL_UNPACK_ROW_LENGTH, &length);
            glPixelStorei_(GL_UNPACK_ROW_LENGTH, bytes / one);
        } else if (w > 0 && h > 0 && w * one <= bytes && (packed = malloc((size_t)w * one * h))) {
            for (int y = 0; y < h; y++) memcpy((char *)packed + (size_t)y * w * one, (const char *)data + (size_t)y * bytes, (size_t)w * one);
            data = packed;
        }
        glPixelStorei_(GL_UNPACK_ALIGNMENT, 1);
    }
    if (sub) glTexSubImage2D_(target, level, 0, 0, w, h, format, type, data);
    else glTexImage2D_(target, level, internal, w, h, 0, format, type, data);
    if (bytes && data) {
        if (g->api != 1) glPixelStorei_(GL_UNPACK_ROW_LENGTH, length);
        glPixelStorei_(GL_UNPACK_ALIGNMENT, align);
    }
    free(packed);
}
void a7x_TexImage2D(struct a7g *g, unsigned target, int level, int internal, int w, int h, int border,
                    unsigned format, unsigned type, const void *data)
{
    a7_use(g);
    if (border <= 1) glTexImage2D_(target, level, internal, w, h, border, format, type, data);
    else upload(g, 0, target, level, internal, w, h, format, type, data, border);
}
void a7x_TexSubImage2D(struct a7g *g, unsigned target, int level, int x, int y, int w, int h,
                       unsigned format, unsigned type, const void *data)
{
    a7_use(g);
    if (y != -1) glTexSubImage2D_(target, level, x, y, w, h, format, type, data);
    else upload(g, 1, target, level, 0, w, h, format, type, data, x);
}

/* what iOS names differently or Mesa has under another name; the engine implements these */
static const char *const extra_extensions[] = { "GL_APPLE_fence", "GL_APPLE_texture_format_BGRA8888",
                                                "GL_APPLE_framebuffer_multisample" };
static unsigned extras(const struct a7g *g) { return g->api >= 2 ? 3 : 2; }

const unsigned char *a7x_GetString(struct a7g *g, unsigned name)
{
    a7_use(g);
    switch (name) {
    case GL_VERSION:                  /* Mesa gives an ES2 context 3.1; iOS 7 says what was asked for */
        snprintf(g->version, sizeof(g->version), g->api == 1 ? "OpenGL ES-CM 1.1 Mesa a7" :
                 g->api == 2 ? "OpenGL ES 2.0 Mesa a7" : "OpenGL ES 3.0 Mesa a7");
        return (const unsigned char *)g->version;
    case GL_SHADING_LANGUAGE_VERSION:
        if (g->api == 1) break;
        return (const unsigned char *)(g->api == 2 ? "OpenGL ES GLSL ES 1.00" : "OpenGL ES GLSL ES 3.00");
    case 0x8A1E:                      /* asked by CA::OGL::GLESContext::update_limits next to GL_EXTENSIONS */
        return (const unsigned char *)"";
    case GL_EXTENSIONS: {
        if (g->extensions) return (const unsigned char *)g->extensions;
        const char *m = (const char *)glGetString_(GL_EXTENSIONS);
        if (!m) return NULL;
        size_t len = strlen(m) + 1;
        for (unsigned i = 0; i < extras(g); i++) len += strlen(extra_extensions[i]) + 1;
        if (!(g->extensions = malloc(len))) return (const unsigned char *)m;
        char *o = g->extensions + sprintf(g->extensions, "%s", m);
        for (unsigned i = 0; i < extras(g); i++) o += sprintf(o, "%s%s", o[-1] == ' ' ? "" : " ", extra_extensions[i]);
        return (const unsigned char *)g->extensions;
    }
    }
    return glGetString_(name);
}
void a7x_GetIntegerv(struct a7g *g, unsigned name, int *value)
{
    a7_use(g);
    glGetIntegerv_(name, value);
    if (name == GL_NUM_EXTENSIONS && value) *value += (int)extras(g);
    else if (name == GL_MAJOR_VERSION && value && g->api == 2) *value = 2;
}
const unsigned char *a7x_GetStringi(struct a7g *g, unsigned name, unsigned index)
{
    a7_use(g);
    if (name == GL_EXTENSIONS) {
        GLint n = 0;
        glGetIntegerv_(GL_NUM_EXTENSIONS, &n);
        if (index >= (unsigned)n && index < (unsigned)n + extras(g))
            return (const unsigned char *)extra_extensions[index - (unsigned)n];
    }
    return glGetStringi_(name, index);
}

/* Apple's compiler takes fragment shaders without a default float precision (QuartzCore has "uniform float
 * threshold;"); Mesa follows the standard. Added after the last #version or #extension line. */
void a7x_ShaderSource(struct a7g *g, unsigned shader, int count, const char *const *string, const int *length)
{
    a7_use(g);
    GLint type = 0;
    glGetShaderiv_(shader, GL_SHADER_TYPE, &type);
    if (type != GL_FRAGMENT_SHADER || count <= 0 || !string) { glShaderSource_(shader, count, string, length); return; }
    static const char add[] = "precision highp float;\n";
    size_t total = 0;
    for (int i = 0; i < count; i++)
        total += length && length[i] >= 0 ? (size_t)length[i] : string[i] ? strlen(string[i]) : 0;
    char *src = malloc(total + sizeof(add) + 2), *o = src;
    if (!src) { glShaderSource_(shader, count, string, length); return; }
    for (int i = 0; i < count; i++) {
        size_t n = length && length[i] >= 0 ? (size_t)length[i] : string[i] ? strlen(string[i]) : 0;
        memcpy(o, string[i], n); o += n;
    }
    *o = 0;
    if (!strstr(src, "precision highp float") && !strstr(src, "precision mediump float") &&
        !strstr(src, "precision lowp float")) {
        char *at = src;
        for (char *line = src; line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
            const char *q = line;
            while (*q == ' ' || *q == '\t') q++;
            if (!strncmp(q, "#extension", 10) || !strncmp(q, "#version", 8)) {
                char *end = strchr(line, '\n');
                at = end ? end + 1 : o;
            }
        }
        memmove(at + sizeof(add) - 1, at, (size_t)(o - at) + 1);
        memcpy(at, add, sizeof(add) - 1);
    }
    const char *one = src;
    glShaderSource_(shader, 1, &one, NULL);
    free(src);
}

void a7x_DeleteObject(struct a7g *g, unsigned name)      /* table 591 serves glDeleteProgram and glDeleteShader */
{
    a7_use(g);
    if (!name) return;
    if (glIsProgram_(name)) glDeleteProgram_(name);
    else glDeleteShader_(name);
}

/* GL_APPLE_fence, which Mesa lacks and QuartzCore uses whether or not it is advertised (update_limits), over sync objects */
static struct fence *fence_find(struct share *s, unsigned id)
{
    struct fence *f = s->fences;
    while (f && f->id != id) f = f->next;
    return f;
}
void a7x_GenFences(struct a7g *g, int n, unsigned *ids)
{
    a7_use(g);
    pthread_mutex_lock(&g->share->lock);
    for (int i = 0; ids && i < n; i++) {
        struct fence *f = calloc(1, sizeof(*f));
        ids[i] = 0;
        if (!f) continue;
        f->id = ids[i] = ++g->share->next_fence; f->next = g->share->fences; g->share->fences = f;
    }
    pthread_mutex_unlock(&g->share->lock);
}
void a7x_DeleteFences(struct a7g *g, int n, const unsigned *ids)
{
    a7_use(g);
    pthread_mutex_lock(&g->share->lock);
    for (int i = 0; ids && i < n; i++)
        for (struct fence **p = &g->share->fences; *p; p = &(*p)->next)
            if ((*p)->id == ids[i]) {
                struct fence *f = *p;
                *p = f->next; if (f->sync) glDeleteSync_(f->sync); free(f);
                break;
            }
    pthread_mutex_unlock(&g->share->lock);
}
void a7x_SetFence(struct a7g *g, unsigned id)
{
    a7_use(g);
    pthread_mutex_lock(&g->share->lock);
    struct fence *f = fence_find(g->share, id);
    if (f) {
        if (f->sync) glDeleteSync_(f->sync);
        f->sync = glFenceSync_(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    pthread_mutex_unlock(&g->share->lock);
}
unsigned char a7x_IsFence(struct a7g *g, unsigned id)
{
    a7_use(g);
    pthread_mutex_lock(&g->share->lock);
    unsigned char r = fence_find(g->share, id) != NULL;
    pthread_mutex_unlock(&g->share->lock);
    return r;
}
static unsigned char fence_wait(struct a7g *g, unsigned id, uint64_t timeout)
{
    a7_use(g);
    pthread_mutex_lock(&g->share->lock);
    struct fence *f = fence_find(g->share, id);
    GLsync sync = f ? f->sync : NULL;
    unsigned char r = 1;
    if (sync) r = glClientWaitSync_(sync, GL_SYNC_FLUSH_COMMANDS_BIT, timeout) != GL_TIMEOUT_EXPIRED;
    pthread_mutex_unlock(&g->share->lock);
    return r;
}
unsigned char a7x_TestFence(struct a7g *g, unsigned id) { return fence_wait(g, id, 0); }
void a7x_FinishFence(struct a7g *g, unsigned id) { fence_wait(g, id, GL_TIMEOUT_IGNORED); }
unsigned char a7x_TestObject(struct a7g *g, unsigned type, unsigned name)
{
    if (type == 0x8A0B /* GL_FENCE_APPLE */) return fence_wait(g, name, 0);
    a7_use(g);
    a7gl_flush(g->a7, 1);        /* texture or vertex array object: finished when everything is */
    return 1;
}
void a7x_FinishObject(struct a7g *g, unsigned type, int name)
{
    if (type == 0x8A0B) fence_wait(g, (unsigned)name, GL_TIMEOUT_IGNORED);
    else a7x_TestObject(g, type, (unsigned)name);
}

void a7x_ResolveMultisample(struct a7g *g)       /* glResolveMultisampleFramebufferAPPLE: read into draw */
{
    a7_use(g);
    GLint type = 0, name = 0, old = 0, w = 0, h = 0;
    glGetFramebufferAttachmentParameteriv_(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv_(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    if (type != GL_RENDERBUFFER) { ONCE("multisample resolve: read attachment is not a renderbuffer"); return; }
    glGetIntegerv_(GL_RENDERBUFFER_BINDING, &old);
    glBindRenderbuffer_(GL_RENDERBUFFER, (GLuint)name);
    glGetRenderbufferParameteriv_(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
    glGetRenderbufferParameteriv_(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
    glBindRenderbuffer_(GL_RENDERBUFFER, (GLuint)old);
    glBlitFramebuffer_(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}
