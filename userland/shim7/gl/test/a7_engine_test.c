/* Host test of a7engine over the Linux build of a7gl: a fake EAGLContext record, the gli names, GL only through
 * the table entries, a fake CAEAGLLayer window and memory surfaces. argv[1]: qc_shaders.py's output. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include "a7engine.h"
#include "a7_index.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the fake platform ---- */
struct surf { uint32_t id, w, h, bpr, fourcc; int refs; uint8_t *mem; };
static struct surf surfs[8];
static unsigned nsurfs, swaps, swap_id, blocks;
static struct surf *surf_new(uint32_t w, uint32_t h, uint32_t fourcc, unsigned bytes)
{
    struct surf *s = &surfs[nsurfs++];
    s->id = 100 + nsurfs; s->w = w; s->h = h; s->bpr = (w * bytes + 63) & ~63u; s->fourcc = fourcc; s->refs = 1;
    s->mem = aligned_alloc(4096, ((size_t)s->bpr * h + 4095) & ~(size_t)4095);
    memset(s->mem, 0x5a, (size_t)s->bpr * h);
    return s;
}
void *a7p_surface_lookup(uint32_t id)
{
    for (unsigned i = 0; i < nsurfs; i++) if (surfs[i].id == id) { surfs[i].refs++; return &surfs[i]; }
    return NULL;
}
void a7p_surface_retain(void *s) { ((struct surf *)s)->refs++; }
void a7p_surface_release(void *s) { ((struct surf *)s)->refs--; }
int a7p_surface_plane(void *ref, uint32_t plane, struct a7_plane *p)
{
    struct surf *s = ref;
    if (plane) return -1;
    memset(p, 0, sizeof(*p));
    p->base = s->mem; p->width = s->w; p->height = s->h; p->bytes_per_row = s->bpr; p->fourcc = s->fourcc; p->id = s->id;
    return 0;
}
void *a7p_block_copy(void *b) { return b; }
void a7p_keep_loaded(void) {}
void a7p_block_dispatch(void *q, void *b) { blocks++; ((void (*)(void))b)(); }
void a7p_queue_retain(void *q) {}
void a7p_queue_release(void *q) {}
void a7p_swap_signal(uint32_t id, uint32_t arg) { swaps++; swap_id = id; }
void a7p_log(const char *line) { printf("    log: %s\n", line); }
static unsigned fired;
static void fire(void) { fired++; }

/* ---- the fake layer ---- */
struct win { struct a7_window w; struct surf *buf[2]; int cur, attached, presents; uint32_t fourcc; };
static int w_create(struct a7_window *w, uint32_t fourcc, const void *cb)
{
    struct win *f = (struct win *)w;
    if (f->attached) return 0;
    f->attached = 1; f->fourcc = fourcc;
    return 1;
}
static void w_detach(struct a7_window *w) { ((struct win *)w)->attached = 0; }
static void *w_surface(struct a7_window *w) { struct win *f = (struct win *)w; return f->buf[f->cur]; }
static int w_present(struct a7_window *w, int one) { struct win *f = (struct win *)w; f->presents++; f->cur ^= 1; return 1; }
static uint32_t w_flags(struct a7_window *w) { return 0x10; }

/* ---- OpenGLES's view: rec+0x20 the context, rec+0x28 the table; a glXxx passes the context first ---- */
struct eagl { struct a7g *ctx; void *front[A7_TABLE_ENTRIES], *back[A7_TABLE_ENTRIES]; };
#define GL(e, name, ret, ...) ((ret (*)(struct a7g *, ##__VA_ARGS__))(e)->front[A7I_##name])
#define V(e, name, ...) GL(e, name, void, ##__VA_ARGS__)

static void context(struct eagl *e, void *share, uint32_t flags)
{
    void *pf;
    CHECK(!gliChoosePixelFormat(&pf, NULL) && pf, "pixel format");
    int r = gliCreateContextWithShared(&e->ctx, pf, share, e->front, e->back, flags);
    CHECK(!r && e->ctx, "create context %#x: %d", flags, r);
    CHECK(!memcmp(e->front, e->back, sizeof(e->front)), "back table");
}
static uint32_t pixel(const struct surf *s, unsigned x, unsigned y)   /* memory row y, BGRA as 0xAARRGGBB */
{
    uint32_t v; memcpy(&v, s->mem + (size_t)y * s->bpr + 4 * x, 4); return v;
}

static unsigned shader(struct eagl *e, unsigned type, const char *src)
{
    unsigned s = GL(e, glCreateShader, unsigned, unsigned)(e->ctx, type);
    V(e, glShaderSource, unsigned, int, const char *const *, const int *)(e->ctx, s, 1, &src, NULL);
    V(e, glCompileShader, unsigned)(e->ctx, s);
    int ok = 0;
    V(e, glGetShaderiv, unsigned, unsigned, int *)(e->ctx, s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[600] = "";
        V(e, glGetShaderInfoLog, unsigned, int, int *, char *)(e->ctx, s, sizeof(log), NULL, log);
        printf("    compile: %s", log);
        return 0;
    }
    return s;
}
static unsigned program(struct eagl *e, const char *vs, const char *fs)
{
    unsigned v = shader(e, GL_VERTEX_SHADER, vs), f = shader(e, GL_FRAGMENT_SHADER, fs);
    unsigned p = GL(e, glCreateProgram, unsigned)(e->ctx);
    V(e, glAttachShader, unsigned, unsigned)(e->ctx, p, v);
    V(e, glAttachShader, unsigned, unsigned)(e->ctx, p, f);
    V(e, glBindAttribLocation, unsigned, unsigned, const char *)(e->ctx, p, 0, "pos");
    V(e, glBindAttribLocation, unsigned, unsigned, const char *)(e->ctx, p, 1, "uv");
    V(e, glLinkProgram, unsigned)(e->ctx, p);
    int ok = 0;
    V(e, glGetProgramiv, unsigned, unsigned, int *)(e->ctx, p, GL_LINK_STATUS, &ok);
    CHECK(ok, "link");
    V(e, glDeleteShader, unsigned)(e->ctx, v);      /* table 591 */
    V(e, glDeleteShader, unsigned)(e->ctx, f);
    return p;
}
static void quad(struct eagl *e, float x0, float y0, float x1, float y1)
{
    const float pos[] = { x0, y0, x1, y0, x0, y1, x1, y1 };
    static const float uv[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    V(e, glVertexAttribPointer, unsigned, int, unsigned, unsigned char, int, const void *)(e->ctx, 0, 2, GL_FLOAT, 0, 0, pos);
    V(e, glVertexAttribPointer, unsigned, int, unsigned, unsigned char, int, const void *)(e->ctx, 1, 2, GL_FLOAT, 0, 0, uv);
    V(e, glEnableVertexAttribArray, unsigned)(e->ctx, 0);
    V(e, glEnableVertexAttribArray, unsigned)(e->ctx, 1);
    V(e, glDrawArrays, unsigned, int, int)(e->ctx, GL_TRIANGLE_STRIP, 0, 4);
}
static void set_surface(struct eagl *e, const struct surf *s, uint32_t target)
{
    uint32_t a[9] = { s->id, target, GL_RGBA, s->w, s->h, GL_BGRA_EXT, 0x8367, 0, 0 };
    uint32_t b[2] = { target, 0 };
    CHECK(!gliSetInteger(e->ctx, 0x38e, a), "0x38e");
    CHECK(!gliSetInteger(e->ctx, 0x399, b), "0x399");
}

static void es2(const char *qc_path)
{
    static struct eagl e, e2;
    void *share = a7_gfxCreateSharedState(NULL, 1, NULL);
    context(&e, share, 0x20);
    context(&e2, share, 0x20);

    const char *ext = (const char *)GL(&e, glGetString, const unsigned char *, unsigned)(e.ctx, GL_EXTENSIONS);
    CHECK(ext && strstr(ext, "GL_APPLE_fence") && strstr(ext, "GL_APPLE_texture_format_BGRA8888"), "extensions");
    CHECK(ext && !strstr(ext, "GL_EXT_shader_framebuffer_fetch"), "softpipe has no framebuffer fetch");
    CHECK(!strncmp((const char *)GL(&e, glGetString, const unsigned char *, unsigned)(e.ctx, GL_VERSION), "OpenGL ES 2.0", 13), "version");
    int size = 0;
    CHECK(!gliGetInteger(NULL, 0xe0, &size) && size == 0x2058, "table bytes");

    /* the layer */
    struct win w = { { 2, w_create, w_detach, w_surface, w_present, 0, w_flags }, { 0 }, 0, 0, 0, 0 };
    w.buf[0] = surf_new(40, 24, A7GL_BGRA, 4); w.buf[1] = surf_new(40, 24, A7GL_BGRA, 4);
    unsigned rb, fbo;
    V(&e, glGenRenderbuffers, int, unsigned *)(e.ctx, 1, &rb);
    V(&e, glBindRenderbuffer, unsigned, unsigned)(e.ctx, GL_RENDERBUFFER, rb);
    CHECK(gliBindViewES(e.ctx, &w.w, 0, 0x8058) == 1 && w.attached && w.fourcc == A7GL_BGRA, "bind view");
    int rw = 0, rh = 0;
    V(&e, glGetRenderbufferParameteriv, unsigned, unsigned, int *)(e.ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &rw);
    V(&e, glGetRenderbufferParameteriv, unsigned, unsigned, int *)(e.ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &rh);
    CHECK(rw == 40 && rh == 24, "drawable storage %dx%d", rw, rh);
    V(&e, glGenFramebuffers, int, unsigned *)(e.ctx, 1, &fbo);
    V(&e, glBindFramebuffer, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, fbo);
    V(&e, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    V(&e, glViewport, int, int, int, int)(e.ctx, 0, 0, 40, 24);

    static const char vs[] = "attribute vec4 pos; attribute vec2 uv; varying vec2 t; void main(){ t=uv; gl_Position=pos; }";
    /* no default precision, as Apple's compiler allows */
    static const char flat[] = "uniform vec4 c; varying highp vec2 t; void main(){ gl_FragColor = c; }";
    static const char tex[] = "#extension GL_OES_standard_derivatives : require\nuniform sampler2D s; varying highp vec2 t; void main(){ gl_FragColor = texture2D(s, t); }";
    unsigned p = program(&e, vs, flat), q = program(&e, vs, tex);

    for (int frame = 0; frame < 2; frame++) {
        V(&e, glBindFramebuffer, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, fbo);
        V(&e, glClearColor, float, float, float, float)(e.ctx, 1, 0, 0, 1);
        V(&e, glClear, unsigned)(e.ctx, GL_COLOR_BUFFER_BIT);
        V(&e, glUseProgram, unsigned)(e.ctx, p);
        int c = GL(&e, glGetUniformLocation, int, unsigned, const char *)(e.ctx, p, "c");
        V(&e, glUniform4f, int, float, float, float, float)(e.ctx, c, 0, 1, frame, 1);
        quad(&e, -1, -1, 0, 0);                    /* GL's lower left quarter */
        struct surf *s = w.buf[w.cur];
        CHECK(gliPresentViewES(e.ctx) == 1 && w.presents == frame + 1, "present %d", frame);
        uint32_t in = frame ? 0xff00ffff : 0xff00ff00;
        CHECK(pixel(s, 5, 18) == in, "frame %d lower left is at the bottom of memory: %08x", frame, pixel(s, 5, 18));
        CHECK(pixel(s, 5, 5) == 0xffff0000 && pixel(s, 30, 18) == 0xffff0000, "rest is red: %08x %08x", pixel(s, 5, 5), pixel(s, 30, 18));
    }
    CHECK(GL(&e, glGetError, unsigned)(e.ctx) == 0, "no GL error after presenting");

    /* a surface as texture, another as render target (as QuartzCore's and CoreVideo's caches do) */
    struct surf *src = surf_new(16, 16, A7GL_BGRA, 4), *dst = surf_new(16, 16, A7GL_BGRA, 4);
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++) {
            uint32_t v = 0xff000000 | (x * 16) << 16 | (y * 16) << 8 | 0x33;
            memcpy(src->mem + y * src->bpr + 4 * x, &v, 4);
        }
    unsigned t, rb2, fbo2;
    V(&e, glGenTextures, int, unsigned *)(e.ctx, 1, &t);
    V(&e, glBindTexture, unsigned, unsigned)(e.ctx, GL_TEXTURE_2D, t);
    set_surface(&e, src, GL_TEXTURE_2D);
    V(&e, glTexParameteri, unsigned, unsigned, int)(e.ctx, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    V(&e, glTexParameteri, unsigned, unsigned, int)(e.ctx, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    V(&e, glGenRenderbuffers, int, unsigned *)(e.ctx, 1, &rb2);
    V(&e, glBindRenderbuffer, unsigned, unsigned)(e.ctx, GL_RENDERBUFFER, rb2);
    set_surface(&e, dst, GL_RENDERBUFFER);
    V(&e, glGenFramebuffers, int, unsigned *)(e.ctx, 1, &fbo2);
    V(&e, glBindFramebuffer, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, fbo2);
    V(&e, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb2);
    CHECK(GL(&e, glCheckFramebufferStatus, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "surface fbo");
    V(&e, glViewport, int, int, int, int)(e.ctx, 0, 0, 16, 16);
    V(&e, glUseProgram, unsigned)(e.ctx, q);
    quad(&e, -1, -1, 1, 1);
    V(&e, glFlush)(e.ctx);
    CHECK(!memcmp(src->mem, dst->mem, (size_t)src->bpr * 16), "surface to surface copy: %08x %08x", pixel(dst, 3, 2), pixel(src, 3, 2));
    CHECK(src->refs == 2 && dst->refs == 2, "surfaces held while bound: %d %d", src->refs, dst->refs);

    /* the second context of the group sees the texture; switching back and forth */
    V(&e2, glBindTexture, unsigned, unsigned)(e2.ctx, GL_TEXTURE_2D, t);
    CHECK(GL(&e2, glIsTexture, unsigned char, unsigned)(e2.ctx, t), "shared texture");
    CHECK(GL(&e, glIsTexture, unsigned char, unsigned)(e.ctx, t), "back to the first");

    /* fences, block fence, swap notification, parameters */
    unsigned f = 0;
    V(&e, glGenFencesAPPLE, int, unsigned *)(e.ctx, 1, &f);
    V(&e, glSetFenceAPPLE, unsigned)(e.ctx, f);
    V(&e, glFinishFenceAPPLE, unsigned)(e.ctx, f);
    CHECK(f && GL(&e, glTestFenceAPPLE, unsigned char, unsigned)(e.ctx, f), "fence");
    V(&e, glDeleteFencesAPPLE, int, const unsigned *)(e.ctx, 1, &f);
    CHECK(!gliSetInteger(e.ctx, 0x263, (void *)1) && !gliSetInteger(e.ctx, 0x264, (void *)fire) && fired == 1 && blocks == 1, "block fence");
    uint32_t note[3] = { 0, 77, 1 };
    CHECK(!gliSetInteger(e.ctx, 0x2c1, note) && swaps == 1 && swap_id == 77, "swap notification");
    int one = 1;
    static const int params[] = { 0x2bd, 0x3e3, 0x3a1, 0x3a0, 0x39f, 0x260 };
    for (unsigned i = 0; i < 6; i++) CHECK(!gliSetInteger(e.ctx, params[i], &one), "parameter %#x", params[i]);

    V(&e, glDeleteTextures, int, const unsigned *)(e.ctx, 1, &t);
    V(&e, glDeleteRenderbuffers, int, const unsigned *)(e.ctx, 1, &rb2);
    CHECK(src->refs == 1 && dst->refs == 1, "released with the objects: %d %d", src->refs, dst->refs);
    V(&e, glDeleteProgram, unsigned)(e.ctx, p);
    CHECK(!GL(&e, glIsProgram, unsigned char, unsigned)(e.ctx, p) || p == 0, "delete program through 591");

    /* QuartzCore's own programs */
    FILE *qc = qc_path ? fopen(qc_path, "rb") : NULL;
    if (qc) {
        static char all[1 << 20];
        size_t n = fread(all, 1, sizeof(all) - 1, qc);
        fclose(qc);
        unsigned total = 0, good = 0;
        for (char *s = all; s < all + n; s += strlen(s) + 1) {
            for (char *r; (r = strstr(s, "2DRect"));) memcpy(r, "2D    ", 6);   /* create_shader does this */
            total++;
            good += shader(&e, strstr(s, "gl_Position") ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER, s) != 0;
        }
        printf("  QuartzCore programs: %u of %u compile\n", good, total);
        CHECK(good == total && total > 10, "QuartzCore programs");
    } else printf("  (no QuartzCore programs given)\n");

    CHECK(gliBindViewES(e.ctx, NULL, 0, 0x8058) == 1 && !w.attached, "detach");
    CHECK(!gliDestroyContext(e2.ctx) && !gliDestroyContext(e.ctx), "destroy");
    a7_gfxReleaseSharedStateAndHash(share, NULL);
}

static void es1(void)
{
    static struct eagl e;
    void *share = a7_gfxCreateSharedState(NULL, 1, NULL);
    context(&e, share, 0x10);
    struct surf *out = surf_new(32, 32, A7GL_BGRA, 4);
    struct win w = { { 2, w_create, w_detach, w_surface, w_present, 0, w_flags }, { out, out }, 0, 0, 0, 0 };
    unsigned rb, fbo, t;
    V(&e, glGenRenderbuffers, int, unsigned *)(e.ctx, 1, &rb);
    V(&e, glBindRenderbuffer, unsigned, unsigned)(e.ctx, GL_RENDERBUFFER, rb);
    CHECK(gliBindViewES(e.ctx, &w.w, 0, 0x8058) == 1, "ES1 bind view");
    V(&e, glGenFramebuffers, int, unsigned *)(e.ctx, 1, &fbo);
    V(&e, glBindFramebuffer, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, fbo);
    V(&e, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned)(e.ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    V(&e, glViewport, int, int, int, int)(e.ctx, 0, 0, 32, 32);
    V(&e, glClearColorx, int, int, int, int)(e.ctx, 0, 0, 0x10000, 0x10000);
    V(&e, glClear, unsigned)(e.ctx, GL_COLOR_BUFFER_BIT);
    V(&e, glMatrixMode, unsigned)(e.ctx, 0x1701);
    V(&e, glLoadIdentity)(e.ctx);
    V(&e, glOrthof, float, float, float, float, float, float)(e.ctx, 0, 32, 0, 32, -1, 1);
    V(&e, glMatrixMode, unsigned)(e.ctx, 0x1700);
    V(&e, glLoadIdentity)(e.ctx);
    V(&e, glTranslatef, float, float, float)(e.ctx, 16, 0, 0);
    V(&e, glGenTextures, int, unsigned *)(e.ctx, 1, &t);
    V(&e, glBindTexture, unsigned, unsigned)(e.ctx, GL_TEXTURE_2D, t);
    /* 1x2 in rows of 32 bytes, as QuartzCore's patched calls give them: the colour is taken from the second row */
    const uint32_t rows[16] = { 0xff0000ff, 0xffffffff, 0xff00ff00, 0, 0, 0, 0, 0, 0xff808080 };
    V(&e, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *)
        (e.ctx, GL_TEXTURE_2D, 0, GL_RGBA, 1, 2, 32, GL_RGBA, GL_UNSIGNED_BYTE, rows);
    V(&e, glTexSubImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *)
        (e.ctx, GL_TEXTURE_2D, 0, 32, -1, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, rows);
    V(&e, glTexParameteri, unsigned, unsigned, int)(e.ctx, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    V(&e, glTexEnvi, unsigned, unsigned, int)(e.ctx, 0x2300, 0x2200, 0x2100);      /* MODULATE */
    V(&e, glEnable, unsigned)(e.ctx, GL_TEXTURE_2D);
    static const float pos[] = { 0, 0, 16, 0, 0, 16, 16, 16 };
    static const float col[] = { 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1 };
    static const float uv[8] = { 0, .75f, 0, .75f, 0, .75f, 0, .75f };
    V(&e, glVertexPointer, int, unsigned, int, const void *)(e.ctx, 2, GL_FLOAT, 0, pos);
    V(&e, glColorPointer, int, unsigned, int, const void *)(e.ctx, 4, GL_FLOAT, 0, col);
    V(&e, glTexCoordPointer, int, unsigned, int, const void *)(e.ctx, 2, GL_FLOAT, 0, uv);
    V(&e, glEnableClientState, unsigned)(e.ctx, 0x8074);
    V(&e, glEnableClientState, unsigned)(e.ctx, 0x8076);
    V(&e, glEnableClientState, unsigned)(e.ctx, 0x8078);
    V(&e, glDrawArrays, unsigned, int, int)(e.ctx, GL_TRIANGLE_STRIP, 0, 4);
    CHECK(GL(&e, glGetError, unsigned)(e.ctx) == 0, "ES1 errors");
    CHECK(gliPresentViewES(e.ctx) == 1, "ES1 present");
    uint32_t v = pixel(out, 24, 26);                /* translated to the right, GL bottom = memory bottom */
    CHECK(v == 0xff808000, "modulated colour %08x", v);
    CHECK(pixel(out, 8, 26) == 0xff0000ff && pixel(out, 24, 5) == 0xff0000ff, "cleared %08x %08x", pixel(out, 8, 26), pixel(out, 24, 5));
    CHECK(!gliDestroyContext(e.ctx) && !w.attached, "destroy detaches");
    a7_gfxReleaseSharedStateAndHash(share, NULL);
}

static void miss(unsigned i, const char *n) { printf("  table %u: Mesa lacks %s\n", i, n); }

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(!gliInitializeLibrary(NULL, NULL, 0, NULL, 0x40000000), "initialize");
    static void *table[A7_TABLE_ENTRIES];
    unsigned real = a7_fill_table(table, miss);
    printf("  table: %u of %u entries are real\n", real, A7_TABLE_ENTRIES);
    es2(argc > 1 ? argv[1] : NULL);
    es1();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
