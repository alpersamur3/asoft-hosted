/*
 * a7gl: OpenGL ES 1/2/3 (Mesa state tracker + zink on Turnip, softpipe as the CPU fallback) behind a small C API.
 * This header is the single truth of the API; only these symbols are exported from a dylib that links liba7gl.a.
 *
 * Rendering is surfaceless: a context has no default framebuffer, everything goes to FBOs. All GL entry points are
 * reached through a7gl_get_proc() and act on the context current on the calling thread.
 */
#ifndef A7GL_H
#define A7GL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef A7GL_API
#define A7GL_API __attribute__((visibility("default")))
#endif

#define A7GL_FOURCC(a, b, c, d) \
    ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

/* Surface layouts (values are the CoreVideo/IOSurface style big-endian fourccs, e.g. 'BGRA'). */
#define A7GL_BGRA A7GL_FOURCC('B', 'G', 'R', 'A') /* bytes B,G,R,A */
#define A7GL_RGBA A7GL_FOURCC('R', 'G', 'B', 'A') /* bytes R,G,B,A */
#define A7GL_L565 A7GL_FOURCC('L', '5', '6', '5') /* 16 bit, R in the high bits */
#define A7GL_L008 A7GL_FOURCC('L', '0', '0', '8') /* 8 bit, sampled as GL_LUMINANCE (L,L,L,1); not renderable on every driver */
#define A7GL_R008 A7GL_FOURCC('R', '0', '0', '8') /* 8 bit, sampled as GL_RED (r,0,0,1): Y plane of 420v for ES3 / EXT_texture_rg */
#define A7GL_LA08 A7GL_FOURCC('L', 'A', '0', '8') /* 16 bit, sampled as GL_LUMINANCE_ALPHA: CbCr plane of 420v for ES2 */
#define A7GL_RG08 A7GL_FOURCC('R', 'G', '0', '8') /* 16 bit, sampled as GL_RG: CbCr plane of 420v */

typedef struct a7surface {
    void *base;          /* first byte of the allocation (IOSurfaceGetBaseAddress) */
    uint32_t surface_id; /* IOSurfaceID, informational */
    uint32_t width, height;
    uint32_t bytes_per_row;
    uint32_t offset;     /* byte offset of this plane from base */
    uint32_t fourcc;     /* A7GL_*; the planes of '420v' are passed as separate a7surface (L008/R008 and LA08/RG08) */
    void *iosurface;     /* IOSurfaceRef or NULL; not used by a7gl */
} a7surface;

typedef struct a7ctx a7ctx;

/* Once per process. Picks zink on Turnip when a GPU is there, else softpipe. The environment variable ASOFT7_GL, or
 * ASOFT7_GL=... in the kernel boot-args, forces "soft" or "gpu". Returns 0, or -1 when no driver could be made
 * (only possible with ASOFT7_GL=gpu). */
A7GL_API int a7gl_init(void);

/* "softpipe (...)" or "zink (...)" after a7gl_init(). */
A7GL_API const char *a7gl_describe(void);

/* api: 1 = ES 1.1, 2 = ES 2.0, 3 = ES 3.0. Mesa may give a newer version of the same family (an api-2 context
 * reports ES 3.x in GL_VERSION). share may be NULL. */
A7GL_API a7ctx *a7gl_context_create(int api, a7ctx *share);
A7GL_API void a7gl_context_destroy(a7ctx *ctx);

/* NULL releases the current context. Returns 0 on success. The viewport and scissor of a new context are 0x0. */
A7GL_API int a7gl_make_current(a7ctx *ctx);

/* GLES 1/2/3 core and extension entry points of Mesa, by their gl... name; NULL if unknown. The returned function
 * is the same for every context and thread. */
A7GL_API void *a7gl_get_proc(const char *glname);

/* The storage of level 0 of the texture bound to target (GL_TEXTURE_2D or GL_TEXTURE_EXTERNAL_OES) of the current
 * context becomes the surface's memory (no copy). ctx must be current.
 *
 * Returns 0, or -1 when the memory cannot be used in place. The GPU driver needs base+offset and bytes_per_row to be
 * multiples of 64 (and the surface in pinnable pages); softpipe takes any stride >= the row size.
 *
 * The caller keeps the memory alive while the texture or renderbuffer uses it. Call again after the CPU or another
 * device changed the contents (as CVOpenGLESTextureCache does): softpipe caches texels. */
A7GL_API int a7gl_bind_surface_texture(a7ctx *ctx, unsigned target, const a7surface *s);

/* The same for the renderbuffer bound to GL_RENDERBUFFER. */
A7GL_API int a7gl_bind_surface_renderbuffer(a7ctx *ctx, const a7surface *s);

/* glFlush; wait=1 also returns only when the GPU has finished and the memory holds the result. Returns 0. */
A7GL_API int a7gl_flush(a7ctx *ctx, int wait);

#ifdef __cplusplus
}
#endif
#endif
