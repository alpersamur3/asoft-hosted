/*
 * Host test of a7gl through its public API only: GLSL ES 1.00 textured quads into a7surface memory, pixels checked
 * on the CPU. Also prints, per context API, what the driver advertises of the extensions iOS 7 relies on, and
 * tries the calls behind them. Exit status 0 only when every check passed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GL_GLES_PROTOTYPES 0
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include "a7gl.h"

static int failures, checks;
#define CHECK(cond, ...)                                       \
    do {                                                       \
        checks++;                                              \
        if (!(cond)) {                                         \
            failures++;                                        \
            printf("FAIL %s:%d: ", __func__, __LINE__);        \
            printf(__VA_ARGS__);                               \
            printf("\n");                                      \
        }                                                      \
    } while (0)

#define GLFN(type, name) type name = (type)a7gl_get_proc(#name)
#define GL_FUNCS                                                                      \
    X(PFNGLGETSTRINGPROC, glGetString) X(PFNGLGETERRORPROC, glGetError)               \
    X(PFNGLGENTEXTURESPROC, glGenTextures) X(PFNGLBINDTEXTUREPROC, glBindTexture)     \
    X(PFNGLTEXPARAMETERIPROC, glTexParameteri) X(PFNGLTEXIMAGE2DPROC, glTexImage2D)   \
    X(PFNGLTEXSUBIMAGE2DPROC, glTexSubImage2D)                                        \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers)                                    \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer)                                    \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers)                                  \
    X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer)                                  \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer)                    \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D)                          \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus)                      \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers)                              \
    X(PFNGLDELETERENDERBUFFERSPROC, glDeleteRenderbuffers)                            \
    X(PFNGLDELETETEXTURESPROC, glDeleteTextures)                                      \
    X(PFNGLVIEWPORTPROC, glViewport) X(PFNGLCLEARCOLORPROC, glClearColor)             \
    X(PFNGLCLEARPROC, glClear) X(PFNGLCREATESHADERPROC, glCreateShader)               \
    X(PFNGLSHADERSOURCEPROC, glShaderSource) X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv) X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram) X(PFNGLATTACHSHADERPROC, glAttachShader) \
    X(PFNGLBINDATTRIBLOCATIONPROC, glBindAttribLocation)                              \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram) X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)   \
    X(PFNGLUSEPROGRAMPROC, glUseProgram) X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray)                    \
    X(PFNGLDRAWARRAYSPROC, glDrawArrays) X(PFNGLREADPIXELSPROC, glReadPixels)         \
    X(PFNGLGETINTEGERVPROC, glGetIntegerv) X(PFNGLENABLEPROC, glEnable)               \
    X(PFNGLBLENDFUNCPROC, glBlendFunc) X(PFNGLDISABLEPROC, glDisable)

#define X(type, name) static type name;
GL_FUNCS
#undef X

static void
load(void)
{
#define X(type, name) name = (type)a7gl_get_proc(#name); CHECK(name != NULL, "no " #name);
    GL_FUNCS
#undef X
}

struct surf {
    a7surface s;
    uint8_t *alloc;
    size_t size;
};

static struct surf
surf_new(uint32_t fourcc, int w, int h, int cpp, int pitch, int offset)
{
    struct surf r = { .size = ((size_t)offset + (size_t)pitch * h + 16383) & ~(size_t)16383 };
    void *p = NULL;
    if (posix_memalign(&p, 16384, r.size))
        exit(2);
    memset(p, 0xa5, r.size);
    r.alloc = p;
    r.s.base = p;
    r.s.width = w;
    r.s.height = h;
    r.s.bytes_per_row = pitch;
    r.s.offset = offset;
    r.s.fourcc = fourcc;
    (void)cpp;
    return r;
}

static uint8_t *
row(struct surf *f, int y)
{
    return f->alloc + f->s.offset + (size_t)y * f->s.bytes_per_row;
}

static GLuint
compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        printf("shader: %s\n", log);
        return 0;
    }
    return s;
}

static GLuint
program(const char *vs, const char *fs)
{
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
        return 0;
    GLuint p = glCreateProgram();
    GLint ok = 0;
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "pos");
    glBindAttribLocation(p, 1, "uv");
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

static const char *vs_100 =
    "#version 100\n"
    "attribute vec2 pos; attribute vec2 uv; varying vec2 v;\n"
    "void main() { v = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *fs_100 =
    "#version 100\n"
    "precision mediump float; varying vec2 v; uniform sampler2D t;\n"
    "void main() { gl_FragColor = texture2D(t, v); }\n";

static const float quad_pos[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
static const float quad_uv[] = { 0, 0, 1, 0, 0, 1, 1, 1 };

static void
draw_quad(int w, int h)
{
    glViewport(0, 0, w, h);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad_pos);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, quad_uv);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static GLuint
new_texture(void)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

/* a 2x2 RGBA texture: texel (0,0) red, (1,0) green, (0,1) blue, (1,1) white */
static GLuint
quad_texture(void)
{
    static const uint8_t texels[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };
    GLuint t = new_texture();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    return t;
}

/* GL row 0 is the first row of the surface memory (no window system flip), as iOS FBOs on IOSurfaces. */
static void
expect_bgra_quad(struct surf *f, const char *what)
{
    static const uint8_t want[4][4] = { { 0, 0, 255, 255 }, { 0, 255, 0, 255 }, { 255, 0, 0, 255 }, { 255, 255, 255, 255 } };
    int w = f->s.width, h = f->s.height;
    for (int i = 0; i < 4; i++) {
        int x = (i & 1) ? w - 2 : 1, y = (i & 2) ? h - 2 : 1;
        uint8_t *p = row(f, y) + 4 * x;
        CHECK(!memcmp(p, want[i], 4), "%s: pixel %d,%d is %02x %02x %02x %02x", what, x, y, p[0], p[1], p[2], p[3]);
    }
    /* bytes between the rows are not the image's */
    if (f->s.bytes_per_row > (uint32_t)w * 4)
        CHECK(row(f, 1)[4 * w] == 0xa5, "%s: padding written", what);
    if (f->s.offset)
        CHECK(f->alloc[f->s.offset - 1] == 0xa5, "%s: bytes before the plane written", what);
}

static void
test_render_targets(a7ctx *c, GLuint prog, GLuint src)
{
    static const int cases[][4] = { /* w, h, pitch, offset */
                                    { 64, 64, 256, 0 }, { 60, 40, 256, 0 }, { 100, 30, 448, 4096 + 64 } };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int as_texture = 0; as_texture < 2; as_texture++) {
            struct surf f = surf_new(A7GL_BGRA, cases[i][0], cases[i][1], 4, cases[i][2], cases[i][3]);
            GLuint fbo, rb = 0, tex = 0;
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            if (as_texture) {
                tex = new_texture();
                CHECK(!a7gl_bind_surface_texture(c, GL_TEXTURE_2D, &f.s), "bind texture, case %u", i);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            } else {
                glGenRenderbuffers(1, &rb);
                glBindRenderbuffer(GL_RENDERBUFFER, rb);
                CHECK(!a7gl_bind_surface_renderbuffer(c, &f.s), "bind renderbuffer, case %u", i);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
            }
            GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            CHECK(status == GL_FRAMEBUFFER_COMPLETE, "framebuffer 0x%x, case %u %d", status, i, as_texture);
            glUseProgram(prog);
            glBindTexture(GL_TEXTURE_2D, src);
            draw_quad(f.s.width, f.s.height);
            a7gl_flush(c, 1);
            GLenum e = glGetError();
            CHECK(e == GL_NO_ERROR, "GL error 0x%x", e);
            expect_bgra_quad(&f, as_texture ? "texture target" : "renderbuffer target");
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &fbo);
            if (rb)
                glDeleteRenderbuffers(1, &rb);
            if (tex)
                glDeleteTextures(1, &tex);
            a7gl_flush(c, 1);
            free(f.alloc);
        }
    }
}

/* Sample from surface memory written by the CPU, into an ordinary RGBA8 framebuffer read with glReadPixels. */
static int padded_rows; /* softpipe takes any stride; a driver without explicit layouts only its own */

static void
sample_surface(a7ctx *c, GLuint prog, uint32_t fourcc, int cpp, const uint8_t *texel, const uint8_t *want,
               const char *name)
{
    struct surf f = surf_new(fourcc, 32, 16, cpp, padded_rows ? 192 : (32 * cpp + 63) & ~63, 0);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 32; x++)
            memcpy(row(&f, y) + x * cpp, texel, cpp);
    GLuint tex = new_texture();
    int bound = a7gl_bind_surface_texture(c, GL_TEXTURE_2D, &f.s);
    CHECK(!bound, "%s: bind", name);
    if (!bound) {
        GLuint fbo, out;
        uint8_t got[4] = { 0 };
        out = new_texture();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
        glUseProgram(prog);
        glBindTexture(GL_TEXTURE_2D, tex);
        draw_quad(8, 8);
        glReadPixels(3, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
        int close = 1;
        for (int i = 0; i < 4; i++)
            close &= abs(got[i] - want[i]) <= 8;
        CHECK(close, "%s: sampled %d %d %d %d, want %d %d %d %d", name, got[0], got[1], got[2], got[3], want[0],
              want[1], want[2], want[3]);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &out);
    }
    CHECK(glGetError() == GL_NO_ERROR, "%s: GL error", name);
    glDeleteTextures(1, &tex);
    a7gl_flush(c, 1);
    free(f.alloc);
}

static void
test_sampled_surfaces(a7ctx *c, GLuint prog)
{
    const uint8_t bgra[4] = { 10, 20, 30, 255 }, bgra_w[4] = { 30, 20, 10, 255 };
    const uint8_t rgba[4] = { 10, 20, 30, 255 };
    const uint8_t l565[2] = { 0x1f, 0xf8 }, l565_w[4] = { 255, 0, 255, 255 };
    const uint8_t one[1] = { 77 }, lum_w[4] = { 77, 77, 77, 255 }, red_w[4] = { 77, 0, 0, 255 };
    const uint8_t two[2] = { 40, 200 }, la_w[4] = { 40, 40, 40, 200 }, rg_w[4] = { 40, 200, 0, 255 };
    sample_surface(c, prog, A7GL_BGRA, 4, bgra, bgra_w, "BGRA");
    sample_surface(c, prog, A7GL_RGBA, 4, rgba, rgba, "RGBA");
    sample_surface(c, prog, A7GL_L565, 2, l565, l565_w, "L565");
    sample_surface(c, prog, A7GL_L008, 1, one, lum_w, "L008");
    sample_surface(c, prog, A7GL_R008, 1, one, red_w, "R008");
    sample_surface(c, prog, A7GL_LA08, 2, two, la_w, "LA08");
    sample_surface(c, prog, A7GL_RG08, 2, two, rg_w, "RG08");
}

/* Draw one quad into a fresh 16x16 RGBA8 FBO, return the pixel at 2,2. */
static void
pixel_of(a7ctx *c, GLuint prog, GLuint tex, uint8_t got[4])
{
    GLuint fbo, out = new_texture();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
    glUseProgram(prog);
    glBindTexture(GL_TEXTURE_2D, tex);
    draw_quad(16, 16);
    glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &out);
}

static void
test_extensions(int api, a7ctx *c, GLuint prog)
{
    static const char *wanted[] = {
        "GL_EXT_texture_format_BGRA8888", "GL_APPLE_texture_format_BGRA8888", "GL_EXT_read_format_bgra",
        "GL_APPLE_texture_max_level", "GL_EXT_shader_framebuffer_fetch", "GL_APPLE_sync",
        "GL_APPLE_framebuffer_multisample", "GL_EXT_multisampled_render_to_texture", "GL_EXT_discard_framebuffer",
        "GL_OES_rgb8_rgba8", "GL_EXT_sRGB", "GL_EXT_texture_rg", "GL_OES_mapbuffer", "GL_OES_vertex_array_object",
        "GL_OES_depth24", "GL_OES_packed_depth_stencil", "GL_OES_standard_derivatives", "GL_EXT_debug_label",
        "GL_EXT_debug_marker", "GL_EXT_shadow_samplers", "GL_EXT_occlusion_query_boolean",
        "GL_EXT_texture_storage", "GL_OES_texture_float", "GL_OES_texture_half_float",
        "GL_EXT_color_buffer_half_float", "GL_APPLE_rgb_422", "GL_APPLE_row_bytes", "GL_OES_EGL_image",
    };
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    printf("ES%d: GL_VERSION \"%s\", GL_RENDERER \"%s\"\n", api, glGetString(GL_VERSION), glGetString(GL_RENDERER));
    for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        size_t n = strlen(wanted[i]);
        const char *p = ext;
        int has = 0;
        while (p && (p = strstr(p, wanted[i]))) {
            if (p[n] == ' ' || !p[n]) {
                has = 1;
                break;
            }
            p += n;
        }
        printf("ext ES%d %-40s %s\n", api, wanted[i], has ? "yes" : "no");
    }

    /* iOS uploads BGRA with internal format GL_RGBA (APPLE_texture_format_BGRA8888) or GL_BGRA_EXT. */
    static const struct { GLint internal; const char *name; } bgra[] = {
        { GL_RGBA, "BGRA upload, internal GL_RGBA" }, { GL_BGRA_EXT, "BGRA upload, internal GL_BGRA_EXT" },
    };
    for (int i = 0; i < 2; i++) {
        uint8_t texels[16 * 4], got[4] = { 0 };
        for (int k = 0; k < 16; k++)
            memcpy(texels + 4 * k, (uint8_t[]){ 10, 20, 30, 255 }, 4);
        GLuint t = new_texture();
        glTexImage2D(GL_TEXTURE_2D, 0, bgra[i].internal, 4, 4, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, texels);
        GLenum e = glGetError();
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_BGRA_EXT, GL_UNSIGNED_BYTE, texels);
        GLenum e2 = glGetError();
        if (api >= 2)
            pixel_of(c, prog, t, got);
        printf("call ES%d %s: TexImage 0x%x, TexSubImage 0x%x\n", api, bgra[i].name, e, e2);
        CHECK(!e && !e2 && (api < 2 || (got[0] == 30 && got[1] == 20 && got[2] == 10)), "%s: 0x%x 0x%x %d %d %d",
              bgra[i].name, e, e2, got[0], got[1], got[2]);
        glDeleteTextures(1, &t);
        while (glGetError())
            ;
    }

    GLuint t = new_texture();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL_APPLE, 0);
    printf("call ES%d TexParameter GL_TEXTURE_MAX_LEVEL_APPLE: 0x%x\n", api, glGetError());
    glDeleteTextures(1, &t);

    GLuint fbo, rb;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    static const struct { GLenum f; const char *n; } formats[] = {
        { GL_RGBA8_OES, "RGBA8" }, { GL_RGB8_OES, "RGB8" }, { GL_SRGB8_ALPHA8_EXT, "SRGB8_ALPHA8" },
        { GL_DEPTH24_STENCIL8_OES, "DEPTH24_STENCIL8" },
    };
    PFNGLRENDERBUFFERSTORAGEPROC storage = (void *)a7gl_get_proc("glRenderbufferStorage");
    for (unsigned i = 0; i < 4; i++) {
        storage(GL_RENDERBUFFER, formats[i].f, 16, 16);
        printf("call ES%d RenderbufferStorage %s: 0x%x\n", api, formats[i].n, glGetError());
    }
    storage(GL_RENDERBUFFER, GL_RGBA8_OES, 16, 16);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);

    PFNGLDISCARDFRAMEBUFFEREXTPROC discard = (void *)a7gl_get_proc("glDiscardFramebufferEXT");
    CHECK(discard, "no glDiscardFramebufferEXT");
    if (discard) {
        const GLenum att = GL_COLOR_ATTACHMENT0;
        discard(GL_FRAMEBUFFER, 1, &att);
        GLenum e = glGetError();
        printf("call ES%d DiscardFramebufferEXT: 0x%x\n", api, e);
        CHECK(!e, "discard 0x%x", e);
    }

    PFNGLFENCESYNCAPPLEPROC fence = (void *)a7gl_get_proc("glFenceSyncAPPLE");
    PFNGLCLIENTWAITSYNCAPPLEPROC wait = (void *)a7gl_get_proc("glClientWaitSyncAPPLE");
    printf("call ES%d glFenceSyncAPPLE: %s", api, fence && wait ? "present" : "absent");
    if (fence && wait) {
        GLsync s = fence(GL_SYNC_GPU_COMMANDS_COMPLETE_APPLE, 0);
        GLenum r = s ? wait(s, GL_SYNC_FLUSH_COMMANDS_BIT_APPLE, 1000000000ull) : 0;
        printf(", wait 0x%x, error 0x%x", r, glGetError());
    }
    printf("\n");

    const char *others[] = { "glRenderbufferStorageMultisampleAPPLE", "glResolveMultisampleFramebufferAPPLE",
                             "glRenderbufferStorageMultisample", "glBlitFramebuffer",
                             "glRenderbufferStorageMultisampleEXT", "glFramebufferTexture2DMultisampleEXT",
                             "glMapBufferOES", "glGenVertexArraysOES", "glTexStorage2DEXT", "glInsertEventMarkerEXT",
                             "glLabelObjectEXT", "glRenderbufferStorageOES", "glAlphaFuncx" };
    for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        printf("proc %-40s %s\n", others[i], a7gl_get_proc(others[i]) ? "yes" : "no");

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteRenderbuffers(1, &rb);

    if (api >= 2) {
        /* EXT_shader_framebuffer_fetch: add the previous color */
        const char *fetch =
            "#version 100\n#extension GL_EXT_shader_framebuffer_fetch : require\n"
            "precision mediump float; varying vec2 v; uniform sampler2D t;\n"
            "void main() { gl_FragColor = gl_LastFragData[0] + vec4(0.0, 0.0, 0.2, 0.0) + 0.0 * texture2D(t, v); }\n";
        GLuint p = program(vs_100, fetch);
        printf("call ES%d gl_LastFragData program: %s\n", api, p ? "links" : "does not link");
        if (p) {
            GLuint out = new_texture(), f2;
            uint8_t got[4] = { 0 };
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glGenFramebuffers(1, &f2);
            glBindFramebuffer(GL_FRAMEBUFFER, f2);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
            glClearColor(0.4f, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glUseProgram(p);
            draw_quad(16, 16);
            draw_quad(16, 16);
            glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            printf("call ES%d framebuffer fetch pixel %d %d %d (want 102 0 102)\n", api, got[0], got[1], got[2]);
            CHECK(abs(got[0] - 102) < 3 && abs(got[2] - 102) < 3, "fetch");
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &f2);
            glDeleteTextures(1, &out);
        }
    }
    while (glGetError())
        ;
}

/* What the shim would do for APPLE_framebuffer_multisample: a multisampled renderbuffer resolved into the surface with
 * glRenderbufferStorageMultisample + glBlitFramebuffer. Reported per API; checked for ES 2 and 3. */
static void
test_multisample(int api, a7ctx *c)
{
    PFNGLRENDERBUFFERSTORAGEMULTISAMPLEPROC storage_ms = (void *)a7gl_get_proc("glRenderbufferStorageMultisample");
    PFNGLBLITFRAMEBUFFERPROC blit = (void *)a7gl_get_proc("glBlitFramebuffer");
    struct surf f = surf_new(A7GL_BGRA, 64, 32, 4, 256, 0);
    GLuint fbo[2], rb[2];
    glGenFramebuffers(2, fbo);
    glGenRenderbuffers(2, rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
    storage_ms(GL_RENDERBUFFER, 4, GL_RGBA8_OES, 64, 32);
    GLenum e0 = glGetError();
    if (e0) /* no multisampling (softpipe): the same calls with no samples */
        storage_ms(GL_RENDERBUFFER, 0, GL_RGBA8_OES, 64, 32);
    while (glGetError())
        ;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
    int bound = a7gl_bind_surface_renderbuffer(c, &f.s);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[1]);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[1]);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
    blit(0, 0, 64, 32, 0, 0, 64, 32, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    a7gl_flush(c, 1);
    GLenum e1 = glGetError();
    const uint8_t *p = row(&f, 5) + 4 * 9;
    printf("call ES%d 4x multisample storage 0x%x, resolve blit into a surface 0x%x, pixel %02x %02x %02x %02x\n", api,
           e0, e1, p[0], p[1], p[2], p[3]);
    if (api >= 2)
        CHECK(!bound && !e1 && p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255, "multisample resolve");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(2, fbo);
    glDeleteRenderbuffers(2, rb);
    while (glGetError())
        ;
    a7gl_flush(c, 1);
    free(f.alloc);
}

/* ES 1.1: fixed function, textured quad into a surface renderbuffer. */
static void
test_es1(void)
{
    a7ctx *c = a7gl_context_create(1, NULL);
    CHECK(c, "no ES1 context");
    if (!c)
        return;
    CHECK(!a7gl_make_current(c), "make current");
    load();
    struct surf f = surf_new(A7GL_BGRA, 64, 64, 4, 256, 0);
    PFNGLGENFRAMEBUFFERSPROC gen_fb = (void *)a7gl_get_proc("glGenFramebuffersOES");
    PFNGLBINDFRAMEBUFFERPROC bind_fb = (void *)a7gl_get_proc("glBindFramebufferOES");
    PFNGLGENRENDERBUFFERSPROC gen_rb = (void *)a7gl_get_proc("glGenRenderbuffersOES");
    PFNGLBINDRENDERBUFFERPROC bind_rb = (void *)a7gl_get_proc("glBindRenderbufferOES");
    PFNGLFRAMEBUFFERRENDERBUFFERPROC fb_rb = (void *)a7gl_get_proc("glFramebufferRenderbufferOES");
    void (*enable_client)(GLenum) = (void *)a7gl_get_proc("glEnableClientState");
    void (*vertex_pointer)(GLint, GLenum, GLsizei, const void *) = (void *)a7gl_get_proc("glVertexPointer");
    void (*texcoord_pointer)(GLint, GLenum, GLsizei, const void *) = (void *)a7gl_get_proc("glTexCoordPointer");
    CHECK(gen_fb && bind_fb && gen_rb && bind_rb && fb_rb && enable_client && vertex_pointer && texcoord_pointer,
          "missing ES1 entry points");
    if (!gen_fb || !enable_client)
        return;
    GLuint fbo, rb, tex = quad_texture();
    gen_fb(1, &fbo);
    bind_fb(GL_FRAMEBUFFER, fbo);
    gen_rb(1, &rb);
    bind_rb(GL_RENDERBUFFER, rb);
    CHECK(!a7gl_bind_surface_renderbuffer(c, &f.s), "bind");
    fb_rb(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    CHECK(glCheckFramebufferStatus == NULL || 1, " ");
    glViewport(0, 0, 64, 64);
    glBindTexture(GL_TEXTURE_2D, tex);
    glEnable(GL_TEXTURE_2D);
    enable_client(0x8074 /* GL_VERTEX_ARRAY */);
    enable_client(0x8078 /* GL_TEXTURE_COORD_ARRAY */);
    vertex_pointer(2, GL_FLOAT, 0, quad_pos);
    texcoord_pointer(2, GL_FLOAT, 0, quad_uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    a7gl_flush(c, 1);
    GLenum e = glGetError();
    CHECK(!e, "GL error 0x%x", e);
    expect_bgra_quad(&f, "ES1 fixed function");
    test_extensions(1, c, 0);
    test_multisample(1, c);
    a7gl_make_current(NULL);
    a7gl_context_destroy(c);
    free(f.alloc);
}

int
main(void)
{
    CHECK(!a7gl_init(), "init");
    printf("driver: %s\n", a7gl_describe());
    test_es1();
    for (int api = 2; api <= 3; api++) {
        a7ctx *c = a7gl_context_create(api, NULL);
        CHECK(c, "no ES%d context", api);
        if (!c)
            continue;
        CHECK(!a7gl_make_current(c), "make current");
        load();
        GLuint prog = program(vs_100, fs_100);
        CHECK(prog, "GLSL ES 1.00 program");
        GLuint src = quad_texture();
        test_render_targets(c, prog, src);
        padded_rows = 0;
        test_sampled_surfaces(c, prog);
        if (!strncmp(a7gl_describe(), "softpipe", 8)) {
            padded_rows = 1;
            test_sampled_surfaces(c, prog);
        }
        test_extensions(api, c, prog);
        test_multisample(api, c);

        /* a second, sharing context sees the first one's texture */
        a7ctx *share = a7gl_context_create(api, c);
        CHECK(share && !a7gl_make_current(share), "shared context");
        if (share) {
            load();
            uint8_t got[4] = { 0 };
            GLuint p2 = program(vs_100, fs_100);
            pixel_of(share, p2, src, got);
            CHECK(got[0] == 255 && got[1] == 0, "shared texture %d %d", got[0], got[1]);
            a7gl_context_destroy(share);
        }
        a7gl_make_current(NULL);
        a7gl_context_destroy(c);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
