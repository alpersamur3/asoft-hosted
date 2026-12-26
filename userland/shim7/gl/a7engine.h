/* a7engine: shared by a7engine.c, the generated thunks, the platform file and the test. */
#ifndef A7ENGINE_H
#define A7ENGINE_H
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include "a7gl.h"

#define A7_TABLE_ENTRIES 0x40b   /* -[EAGLContext initWithAPI:properties:]: front table rec+0x28..rec+0x2080 */

struct a7g;                       /* the "GLI context": first argument of every table entry */
void a7_use(struct a7g *g);       /* make it current on this thread if it is not */
long a7_noop(void);
unsigned a7_fill_table(void **table, void (*missing)(unsigned, const char *));

/* ---- the platform (a7plat_ios.c; the host test has its own) ---- */
struct a7_plane { void *base; uint32_t offset, width, height, bytes_per_row, fourcc, id, planes; };
void *a7p_surface_lookup(uint32_t id);                  /* retained */
void a7p_surface_retain(void *surface);
void a7p_surface_release(void *surface);
int a7p_surface_plane(void *surface, uint32_t plane, struct a7_plane *out);   /* 0 ok; fourcc = IOSurface format */
void *a7p_block_copy(void *block);
void a7p_block_dispatch(void *queue, void *block);      /* runs it on the queue (NULL: a global one), then releases */
void a7p_queue_retain(void *queue);
void a7p_queue_release(void *queue);
void a7p_swap_signal(uint32_t swap, uint32_t arg);
void a7p_log(const char *line);
void a7p_keep_loaded(void);                             /* the engine stays in the process when OpenGLES closes it */

/* ---- what OpenGLES calls (dlsym: _eagl_gli_names and gliInitializeLibrary) ---- */
#define A7_EXPORT __attribute__((visibility("default")))
void *a7_gfxCreateSharedState(const uint32_t *renderer, int count, void *compute);
void *a7_gfxRetainSharedStateAndHash(void *shared, void *hash);
void a7_gfxReleaseSharedStateAndHash(void *shared, void *hash);

A7_EXPORT void gliTerminateLibrary(void);
A7_EXPORT int gliInitializeLibrary(void *service, const char *legacy, int count, void *unused, uint32_t flags);
A7_EXPORT int gliChoosePixelFormat(void **out, const uint32_t *attribs);
A7_EXPORT int gliDestroyPixelFormat(void *pf);
A7_EXPORT int gliQueryRendererInfo(void *out, void *mask, void *count);
A7_EXPORT int gliDestroyRendererInfo(void *info);
A7_EXPORT int gliCreateContext(struct a7g **out, const void *pf, void *shared, void **front, void **back, uint32_t flags);
A7_EXPORT int gliCreateContextWithShared(struct a7g **out, const void *pf, void *shared, void **front, void **back, uint32_t flags);
A7_EXPORT int gliDestroyContext(struct a7g *g);
A7_EXPORT int gliAttachDrawable(struct a7g *g, void *drawable);
A7_EXPORT int gliAttachDrawableWithOptions(struct a7g *g, void *drawable, void *options);
A7_EXPORT int gliSetInteger(struct a7g *g, int name, void *value);
A7_EXPORT int gliGetInteger(struct a7g *g, int name, int *value);
A7_EXPORT int gliGetAttribute(struct a7g *g, int name, void *value);
A7_EXPORT int gliSetAttribute(struct a7g *g, int name, const void *value);
A7_EXPORT int gliCopyAttributes(struct a7g *dst, struct a7g *src, uint32_t mask);
A7_EXPORT void *gliGetMemoryAnnotationList(struct a7g *g, void *count);
A7_EXPORT int gliGetVersion(int *major, int *minor, int *generation);
A7_EXPORT int gliBindViewES(struct a7g *g, void *window, int retained, uint32_t internalformat);
A7_EXPORT int gliPresentViewES(struct a7g *g);

/* the window object QuartzCore's -[CAEAGLLayer nativeWindow] builds (native_window_attach/_detach/
 * _begin_iosurface/_swap/_begin_properties), at these offsets */
struct a7_window {
    int version;                                                          /* +0x00 */
    int (*create)(struct a7_window *, uint32_t fourcc, const void *callbacks);  /* +0x08 */
    void (*detach)(struct a7_window *);                                   /* +0x10 */
    void *(*surface)(struct a7_window *);                                 /* +0x18 IOSurfaceRef */
    int (*present)(struct a7_window *, int);                              /* +0x20 */
    void (*collect)(struct a7_window *);                                  /* +0x28 */
    uint32_t (*flags)(struct a7_window *);                                /* +0x30, version >= 2 */
};

/* hand-written table entries (indices in gen_thunks.py SPECIAL) */
void a7x_DeleteTextures(struct a7g *, int, const unsigned *);
void a7x_FramebufferTexture2D(struct a7g *, unsigned, unsigned, unsigned, unsigned, int);
void a7x_DeleteRenderbuffers(struct a7g *, int, const unsigned *);
void a7x_TexImage2D(struct a7g *, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
void a7x_TexSubImage2D(struct a7g *, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
void a7x_Flush(struct a7g *);
void a7x_GetIntegerv(struct a7g *, unsigned, int *);
const unsigned char *a7x_GetString(struct a7g *, unsigned);
const unsigned char *a7x_GetStringi(struct a7g *, unsigned, unsigned);
void a7x_ShaderSource(struct a7g *, unsigned, int, const char *const *, const int *);
void a7x_DeleteObject(struct a7g *, unsigned);
void a7x_GenFences(struct a7g *, int, unsigned *);
void a7x_DeleteFences(struct a7g *, int, const unsigned *);
void a7x_SetFence(struct a7g *, unsigned);
unsigned char a7x_IsFence(struct a7g *, unsigned);
unsigned char a7x_TestFence(struct a7g *, unsigned);
void a7x_FinishFence(struct a7g *, unsigned);
unsigned char a7x_TestObject(struct a7g *, unsigned, unsigned);
void a7x_FinishObject(struct a7g *, unsigned, int);
void a7x_ResolveMultisample(struct a7g *);
#endif
