/* liba7: the record conversions. Pure C (stdint/string only) so test/a7_test.c runs them on the PC.
 *
 * "7"  = the layout iOS 7.1.2's frameworks expect (read from the iOS 7 dyld cache),
 * "16" = the layout today's kernel (IOSurface.kext / IOMobileFramebufferLegacy, 24A446) speaks, read from
 *        iOS 16.7.16's IOSurface.framework / IOMobileFramebuffer.framework.
 * Each offset names the function it was read from. "rec" = iOS 7's 0x550-byte client record (kernel struct at
 * rec+8); "cli16" = iOS 16's client object (kernel struct at cli16+0x68, from __ioSurfaceClientCreateWithLockResult
 * copying the reply to x0+0x68). Offsets below are relative to the kernel struct, or to the swap record.
 */
#ifndef A7_CONV_H
#define A7_CONV_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ---------------- IOSurface ---------------- */
#define A7_SURF7_SIZE   0x548u  /* iOS 7 _IOSurfaceClientCreate: size 0x548 at sp+0x18, out = rec+8 */
#define A7_SURF16_SIZE  0xa68u  /* iOS 16 _IOSurfaceClientCreateChild / _IOSurfaceClientLookup: size 0xa68 */
#define A7_PLANES7_MAX  32u     /* (0x548 - 0x48) / 0x28 */
#define A7_PLANES16_MAX 20u     /* (0xa68 - 0x68) / 0x80 */

/* iOS 7 kernel struct */
#define S7_BASE       0x00  /* _IOSurfaceClientGetBaseAddress: rec+0x08 */
#define S7_SHARED     0x08  /* _IOSurfaceClientGetSeed / IsInUse / BindAccel: rec+0x10 */
#define S7_ID         0x10  /* _IOSurfaceClientGetID: rec+0x18 */
#define S7_ALLOC      0x14  /* _IOSurfaceClientGetAllocSize: rec+0x1c */
#define S7_WIDTH      0x18  /* _IOSurfaceClientGetWidth: rec+0x20 */
#define S7_HEIGHT     0x1c  /* _IOSurfaceClientGetHeight: rec+0x24 */
#define S7_BPR        0x20  /* _IOSurfaceClientGetBytesPerRow: rec+0x28 */
#define S7_OFFSET     0x24  /* _IOSurfaceClientGetBaseAddress: rec+0x2c */
#define S7_FORMAT     0x28  /* _IOSurfaceClientGetPixelFormat: rec+0x30 */
#define S7_FLUSHLEN   0x2c  /* _IOSurfaceClientFlushProcessorCaches: rec+0x34 */
#define S7_PLANECOUNT 0x30  /* _IOSurfaceClientGetPlaneCount: rec+0x38 */
#define S7_MISC34     0x34  /* not read by any iOS 7 accessor; carried from 16's +0x3c */
#define S7_BPE        0x38  /* _IOSurfaceClientGetBytesPerElement: rec+0x40 (u16) */
#define S7_EW         0x3a  /* _IOSurfaceClientGetElementWidth: rec+0x42 (u8) */
#define S7_EH         0x3b  /* _IOSurfaceClientGetElementHeight: rec+0x43 (u8) */
#define S7_CACHEMODE  0x3c  /* _IOSurfaceClientGetCacheMode: rec+0x44 */
#define S7_SEED       0x40  /* _IOSurfaceClientLock writes/returns rec+0x48 */
#define S7_PLANE0     0x48  /* _IOSurfaceClientGetWidthOfPlane: rec+0x50 + n*0x28 */
#define S7_PLANE_STRIDE 0x28
#define P7_SHARED 0x00      /* _IOSurfaceClientGetSeedOfPlane / BindAccelOnPlane: plane+0 */
#define P7_WIDTH  0x08      /* _IOSurfaceClientGetWidthOfPlane */
#define P7_HEIGHT 0x0c      /* _IOSurfaceClientGetHeightOfPlane */
#define P7_SIZE   0x10      /* not read by iOS 7; plane size */
#define P7_OFFSET 0x14      /* _IOSurfaceClientGetBaseAddressOfPlane: rec+8+0x5c */
#define P7_BPR    0x18      /* _IOSurfaceClientGetBytesPerRowOfPlane */
#define P7_BPE    0x20      /* _IOSurfaceClientGetBytesPerElementOfPlane (u16) */
#define P7_EW     0x22      /* _IOSurfaceClientGetElementWidthOfPlane */
#define P7_EH     0x23      /* _IOSurfaceClientGetElementHeightOfPlane */
#define P7_SEED   0x24      /* _IOSurfaceClientLockPlane: plane+0x24 */

/* iOS 16 kernel struct (cli16 offset - 0x68) */
#define S16_BASE       0x00  /* _IOSurfaceClientGetBaseAddress: +0x68 */
#define S16_SHARED     0x08  /* _IOSurfaceClientGetSeed: +0x70 */
#define S16_ID         0x18  /* _IOSurfaceClientGetID / _IOSurfaceClientLock: +0x80 */
#define S16_ALLOC      0x1c  /* _IOSurfaceClientGetAllocSize: +0x84 */
#define S16_WIDTH      0x20  /* _IOSurfaceClientGetWidth: +0x88 */
#define S16_HEIGHT     0x24  /* _IOSurfaceClientGetHeight: +0x8c */
#define S16_BPR        0x28  /* _IOSurfaceClientGetBytesPerRow: +0x90 */
#define S16_OFFSET     0x2c  /* _IOSurfaceClientGetBaseAddress: +0x94 */
#define S16_FORMAT     0x30  /* _IOSurfaceClientGetPixelFormat: +0x98 */
#define S16_FLUSHLEN   0x34  /* _IOSurfaceClientFlushProcessorCaches: +0x9c */
#define S16_PLANECOUNT 0x38  /* _IOSurfaceClientGetPlaneCount: +0xa0 */
#define S16_MISC3C     0x3c
#define S16_BPE        0x40  /* _IOSurfaceClientGetBytesPerElement: +0xa8 (u16) */
#define S16_EW         0x42  /* _IOSurfaceClientGetElementWidth: +0xaa */
#define S16_EH         0x43  /* _IOSurfaceClientGetElementHeight: +0xab */
#define S16_CACHEMODE  0x44  /* _IOSurfaceClientGetCacheMode: +0xac */
#define S16_SEED       0x48  /* _IOSurfaceClientLock: +0xb0 */
#define S16_PLANE0     0x68  /* _IOSurfaceClientGetWidthOfPlane: +0xd0 + n*0x80 */
#define S16_PLANE_STRIDE 0x80
#define P16_WIDTH  0x00      /* _IOSurfaceClientGetWidthOfPlane */
#define P16_HEIGHT 0x04      /* _IOSurfaceClientGetHeightOfPlane: +0xd4 */
#define P16_OFFSET 0x0c      /* _IOSurfaceClientGetOffsetOfPlane: +0xdc */
#define P16_BPR    0x10      /* _IOSurfaceClientGetBytesPerRowOfPlane: +0xe0 */
#define P16_SIZE   0x14      /* _IOSurfaceClientGetSizeOfPlane: +0xe4 */
#define P16_BPE    0x18      /* _IOSurfaceClientGetBytesPerElementOfPlane: +0xe8 */
#define P16_EW     0x1a      /* _IOSurfaceClientGetElementWidthOfPlane: +0xea */
#define P16_EH     0x1b      /* _IOSurfaceClientGetElementHeightOfPlane: +0xeb */

static inline uint16_t a7_r16(const void *p, size_t o) { uint16_t v; memcpy(&v, (const uint8_t *)p + o, 2); return v; }
static inline uint32_t a7_r32(const void *p, size_t o) { uint32_t v; memcpy(&v, (const uint8_t *)p + o, 4); return v; }
static inline uint64_t a7_r64(const void *p, size_t o) { uint64_t v; memcpy(&v, (const uint8_t *)p + o, 8); return v; }
static inline void a7_w16(void *p, size_t o, uint16_t v) { memcpy((uint8_t *)p + o, &v, 2); }
static inline void a7_w32(void *p, size_t o, uint32_t v) { memcpy((uint8_t *)p + o, &v, 4); }
static inline void a7_w64(void *p, size_t o, uint64_t v) { memcpy((uint8_t *)p + o, &v, 8); }

/* The kernel's answer converted into iOS 7's struct. shared7 is our iOS-7-shaped copy of the shared page.
 * A base of -1 means "this client already has it mapped" (iOS 16 _IOSurfaceClientLookupFromMachPort: cmn x8,#1);
 * iOS 7 says the same with 0 (its _IOSurfaceClientLookupFromMachPort: cbz on rec+8). */
static inline void a7_surface_16to7(const uint8_t *in, uint8_t *out, const void *shared7)
{
    static const struct { uint16_t from, to; } words[] = {
        { S16_ID, S7_ID }, { S16_ALLOC, S7_ALLOC }, { S16_WIDTH, S7_WIDTH }, { S16_HEIGHT, S7_HEIGHT },
        { S16_BPR, S7_BPR }, { S16_OFFSET, S7_OFFSET }, { S16_FORMAT, S7_FORMAT }, { S16_FLUSHLEN, S7_FLUSHLEN },
        { S16_PLANECOUNT, S7_PLANECOUNT }, { S16_MISC3C, S7_MISC34 }, { S16_CACHEMODE, S7_CACHEMODE },
        { S16_SEED, S7_SEED },
    };
    uint64_t base = a7_r64(in, S16_BASE);
    uint32_t n = a7_r32(in, S16_PLANECOUNT), i;
    memset(out, 0, A7_SURF7_SIZE);
    a7_w64(out, S7_BASE, base == UINT64_MAX ? 0 : base);
    a7_w64(out, S7_SHARED, (uint64_t)(uintptr_t)shared7);
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        a7_w32(out, words[i].to, a7_r32(in, words[i].from));
    a7_w16(out, S7_BPE, a7_r16(in, S16_BPE));
    out[S7_EW] = in[S16_EW];
    out[S7_EH] = in[S16_EH];
    if (n > A7_PLANES16_MAX) n = A7_PLANES16_MAX;
    a7_w32(out, S7_PLANECOUNT, n);
    for (i = 0; i < n; i++) {
        const uint8_t *p = in + S16_PLANE0 + i * S16_PLANE_STRIDE;
        uint8_t *q = out + S7_PLANE0 + i * S7_PLANE_STRIDE;
        a7_w64(q, P7_SHARED, (uint64_t)(uintptr_t)shared7);
        a7_w32(q, P7_WIDTH, a7_r32(p, P16_WIDTH));
        a7_w32(q, P7_HEIGHT, a7_r32(p, P16_HEIGHT));
        a7_w32(q, P7_SIZE, a7_r32(p, P16_SIZE));
        a7_w32(q, P7_OFFSET, a7_r32(p, P16_OFFSET));
        a7_w32(q, P7_BPR, a7_r32(p, P16_BPR));
        a7_w16(q, P7_BPE, a7_r16(p, P16_BPE));
        q[P7_EW] = p[P16_EW];
        q[P7_EH] = p[P16_EH];
        a7_w32(q, P7_SEED, a7_r32(in, S16_SEED));
    }
}

/* The shared page. iOS 7: accel u32 +0, mask u32 +4 (_IOSurfaceClientBindAccel), seed +8 (GetSeed), in use +0xc
 * (IsInUse), YCbCr matrix +0x10 (GetYCbCrMatrix), attribute bytes +0x14 (CopyValue/CopyAllValues, ldr w8,[x26,#0x14]).
 * iOS 16: accel u16 +8, mask u16 +0xa (_IOSurfaceClientNeedsBindAccel), seed +0xc (GetSeed), tiled u8 +0x14 (IsTiled),
 * in use two u32 at +0x18/+0x1c (IsInUseForCategory), matrix +0x24 (GetYCbCrMatrix), attribute bytes +0x28
 * (CopyAllValues / UpdateNonBulkValueCache). */
#define SH7_ACCEL 0x00
#define SH7_MASK  0x04
#define SH7_SEED  0x08
#define SH7_INUSE 0x0c
#define SH7_MATRIX 0x10
#define SH7_ATTR  0x14
#define SH7_SIZE  0x18
#define SH16_ACCEL 0x08
#define SH16_MASK  0x0a
#define SH16_SEED  0x0c
#define SH16_TILED 0x14
#define SH16_INUSE 0x18
#define SH16_MATRIX 0x24
#define SH16_ATTR  0x28

/* attr_min: liba7 raises it when a value's XML did not fit the buffer iOS 7 sized from this word. The word is
 * never 0: iOS 7 must always ask the kernel, another process may have set a value since the last refresh. */
static inline uint32_t a7_shared_attr(uint32_t attr16, uint32_t attr_min)
{
    uint64_t v = (uint64_t)attr16 * 4 + 0x4000;
    if (v < attr_min) v = attr_min;
    return v > 0xf00000 ? 0xf00000 : (uint32_t)v;
}
static inline void a7_shared_16to7(const volatile uint8_t *real, uint8_t *out, uint32_t attr_min)
{
    const uint8_t *r = (const uint8_t *)real;
    a7_w32(out, SH7_ACCEL, a7_r16(r, SH16_ACCEL));
    a7_w32(out, SH7_MASK, a7_r16(r, SH16_MASK));
    a7_w32(out, SH7_SEED, a7_r32(r, SH16_SEED));
    a7_w32(out, SH7_INUSE, a7_r32(r, SH16_INUSE) | a7_r32(r, SH16_INUSE + 4));
    a7_w32(out, SH7_MATRIX, a7_r32(r, SH16_MATRIX));
    a7_w32(out, SH7_ATTR, a7_shared_attr(a7_r32(r, SH16_ATTR), attr_min));
}

/* ---------------- IOMobileFramebuffer swap record ---------------- */
#define A7_SWAP7_SIZE  0x138u  /* iOS 7 _kern_SwapEnd: structureInputSize */
#define A7_SWAP16_SIZE 0x46cu  /* iOS 16 _kern_SwapEnd / _kern_SwapBegin (bzero 0x46c) */

/* iOS 7: record = fb+0x18 */
#define W7_TS        0x000  /* _iomfb_SwapSetTimestamps: types 1,2,3 -> fb+0x18,+0x20,+0x28 */
#define W7_ID        0x018  /* _kern_SwapBegin: fb+0x30 */
#define W7_SURF      0x01c  /* _kern_SwapSetLayer: fb+0x34 + 4*layer */
#define W7_SRC       0x02c  /* _kern_SwapSetLayer: stp at fb+0x44 + 16*layer {x,y,w,h} */
#define W7_UISUB     0x06c  /* _kern_SwapSetLayer / _IOMobileFramebufferSwapSetUISubRegion (2 layers); 16 has none */
#define W7_EDGEMODE  0x0ac  /* _IOMobileFramebufferSwapUIEdgeBlendMode: fb+0xc4 + 4*layer (2 layers) */
#define W7_EDGECOV   0x0bc  /* same: fb+0xd4 + 4*layer, float */
#define W7_DST       0x0cc  /* _kern_SwapSetLayer: fb+0xe4 + 16*layer */
#define W7_UPDATED   0x10c  /* _kern_SwapSetLayer: fb+0x124 */
#define W7_DISABLED  0x110  /* _kern_SwapSetLayer: fb+0x128 */
#define W7_BG        0x114  /* _IOMobileFramebufferSwapSetBackgroundColor: fb+0x12c */
#define W7_GAMMA     0x118  /* _IOMobileFramebufferSwapSetGammaTable: fb+0x130 */
#define W7_TRANSFORM 0x11c  /* _kern_SwapSetLayer: fb+0x134 + 4*layer */
#define W7_EDGEALPHA 0x12c  /* _IOMobileFramebufferSwapSetVideoDestEdgeAlpha / SetLayer(layer 2): fb+0x144 */

/* iOS 16: record = fb+0x18 */
#define W16_TS        0x000  /* _iomfb_SwapSetTimestamps (table at 0x1af22d840): types 1,2,3 -> fb+0x18,+0x20,+0x28 */
#define W16_ID        0x050  /* _kern_SwapBegin: fb+0x68 */
#define W16_SURF      0x054  /* _kern_SwapSetLayer: fb+0x6c + 4*layer */
#define W16_SRC       0x064  /* _kern_SwapSetLayer: fb+0x7c + 16*layer */
#define W16_EDGEMODE  0x0a4  /* _kern_SwapSetLayer (=1) / SwapUIEdgeBlendMode: fb+0xbc + 4*layer */
#define W16_EDGECOV   0x0b4  /* same: fb+0xcc + 4*layer */
#define W16_DST       0x0c4  /* _kern_SwapSetLayer: fb+0xdc + 16*layer */
#define W16_UPDATED   0x104  /* _kern_SwapSetLayer: fb+0x11c */
#define W16_DISABLED  0x108  /* _kern_SwapSetLayer: fb+0x120 */
#define W16_BG        0x10c  /* _IOMobileFramebufferSwapSetBackgroundColor: fb+0x124 */
#define W16_GAMMA     0x110  /* _IOMobileFramebufferSwapSetGammaTable: fb+0x128 */
#define W16_TRANSFORM 0x114  /* _kern_SwapSetLayer: fb+0x12c + 4*layer (same codes as iOS 7) */
#define W16_EDGEALPHA 0x124  /* _kern_SwapSetLayer(layer 2): 8 x u16 0x03ff at fb+0x13c */

/* ts_delta = mach_continuous_time - mach_absolute_time: iOS 16 passes every swap timestamp through
 * _kern_ingest_timestamp (absolute -> continuous), iOS 7 writes mach_absolute_time. */
static inline void a7_swap_7to16(const uint8_t *in, uint8_t *out, uint64_t ts_delta)
{
    uint32_t updated = a7_r32(in, W7_UPDATED), off = 0, i;
    memset(out, 0, A7_SWAP16_SIZE);
    for (i = 0; i < 3; i++) {
        uint64_t t = a7_r64(in, W7_TS + 8 * i);
        a7_w64(out, W16_TS + 8 * i, t ? t + ts_delta : 0);
    }
    a7_w32(out, W16_ID, a7_r32(in, W7_ID));
    for (i = 0; i < 4; i++) {
        uint32_t surf = a7_r32(in, W7_SURF + 4 * i);
        a7_w32(out, W16_SURF + 4 * i, surf);
        if ((updated & (1u << i)) && !surf) off |= 1u << i;
        /* iOS 7's SwapBegin does not clear rectangles and transforms; drop what an earlier swap left */
        if (!(updated & (1u << i)) || !surf) continue;
        memcpy(out + W16_SRC + 16 * i, in + W7_SRC + 16 * i, 16);
        memcpy(out + W16_DST + 16 * i, in + W7_DST + 16 * i, 16);
        a7_w32(out, W16_TRANSFORM + 4 * i, a7_r32(in, W7_TRANSFORM + 4 * i));
        a7_w32(out, W16_EDGEMODE + 4 * i, i < 2 ? a7_r32(in, W7_EDGEMODE + 4 * i) : 1);
        if (i < 2) a7_w32(out, W16_EDGECOV + 4 * i, a7_r32(in, W7_EDGECOV + 4 * i));
        if (i == 2 && a7_r32(in, W7_EDGEALPHA))
            for (unsigned k = 0; k < 8; k++) a7_w16(out, W16_EDGEALPHA + 2 * k, 0x03ff);
    }
    a7_w32(out, W16_UPDATED, updated);
    /* iOS 7 sets a layer's bit in the second mask when it has no surface, and also when the surface is to be taken as opaque (_kern_SwapSetLayer
     * without option bit 0): a frame of h46 has layer 0, surface 2, the whole panel, and the bit set. Today it says that the layer is off. */
    a7_w32(out, W16_DISABLED, off | (a7_r32(in, W7_DISABLED) & updated & 0x80000000u));
    /* bit 31 of the masks: the colour behind the layers was set in this swap. Without it iOS 7 leaves the opaque black of its start in the record, and
     * today's driver takes only 0 there. */
    a7_w32(out, W16_BG, updated & 0x80000000u ? a7_r32(in, W7_BG) : 0);
    a7_w32(out, W16_GAMMA, a7_r32(in, W7_GAMMA));
}

/* ---------------- OSSerialize binary -> XML ----------------
 * iOS 7's IOCFUnserialize reads XML only; today's kernel may answer in the binary form (iOS 16 reads replies
 * with IOCFUnserializeWithSize, which takes both). Format: libkern OSSerializeBinary.cpp. */
#define OSB_MAX_OBJECTS 4096
struct a7_x {
    const uint8_t *in; size_t len, pos;
    char *out; size_t cap, n;
    uint32_t obj[OSB_MAX_OBJECTS]; uint32_t nobj;
    int bad, depth, replay;
};
static inline void a7_xput(struct a7_x *x, const void *s, size_t n)
{
    if (x->n + n >= x->cap) { x->bad = 1; return; }
    memcpy(x->out + x->n, s, n); x->n += n;
}
static inline void a7_xs(struct a7_x *x, const char *s) { a7_xput(x, s, strlen(s)); }
static inline void a7_xtext(struct a7_x *x, const uint8_t *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '<') a7_xs(x, "&lt;");
        else if (s[i] == '>') a7_xs(x, "&gt;");
        else if (s[i] == '&') a7_xs(x, "&amp;");
        else a7_xput(x, s + i, 1);
    }
}
static inline uint32_t a7_xword(struct a7_x *x)
{
    if (x->pos + 4 > x->len) { x->bad = 1; return 0x80000000u; }
    uint32_t w = a7_r32(x->in, x->pos); x->pos += 4; return w;
}
/* Returns the object's endCollection bit. as_key: a dictionary key, written <key>. */
static inline int a7_xobject(struct a7_x *x, int as_key)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t start = x->pos;
    uint32_t w = a7_xword(x), type = w & 0x7f000000u, n = w & 0x00ffffffu;
    int end = (w >> 31) & 1;
    if (x->bad || ++x->depth > 24) { x->bad = 1; return 1; }
    if (type == 0x0c000000u) {                              /* kOSSerializeObject: a reference to an earlier one */
        if (n >= x->nobj) { x->bad = 1; x->depth--; return 1; }
        size_t back = x->pos;
        x->pos = x->obj[n]; x->replay++;
        a7_xobject(x, as_key);
        x->replay--; x->pos = back; x->depth--;
        return end;
    }
    if (!x->replay) {
        if (x->nobj >= OSB_MAX_OBJECTS) { x->bad = 1; x->depth--; return 1; }
        x->obj[x->nobj++] = (uint32_t)start;
    }
    if (type == 0x01000000u || type == 0x02000000u || type == 0x03000000u) {
        const char *tag = type == 0x01000000u ? "dict" : type == 0x02000000u ? "array" : "set";
        a7_xs(x, "<"); a7_xs(x, tag); a7_xs(x, ">");
        while (n && !x->bad) {
            int last;
            if (type == 0x01000000u) { a7_xobject(x, 1); last = a7_xobject(x, 0); }
            else last = a7_xobject(x, 0);
            if (last) break;
        }
        a7_xs(x, "</"); a7_xs(x, tag); a7_xs(x, ">");
    } else if (type == 0x04000000u) {                        /* number: n = bits, 8 bytes follow */
        if (x->pos + 8 > x->len) x->bad = 1;
        else {
            uint64_t v = a7_r64(x->in, x->pos); x->pos += 8;
            char t[64], h[17]; int k = 0, j = 0;
            do { h[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
            memcpy(t, "<integer size=\"", 15); j = 15;
            if (n >= 10) t[j++] = (char)('0' + n / 10 % 10);
            t[j++] = (char)('0' + n % 10);
            memcpy(t + j, "\">0x", 4); j += 4;
            while (k) t[j++] = h[--k];
            a7_xput(x, t, (size_t)j); a7_xs(x, "</integer>");
        }
    } else if (type == 0x0b000000u) {
        a7_xs(x, n ? "<true/>" : "<false/>");
    } else if (type == 0x08000000u || type == 0x09000000u || type == 0x0a000000u) {
        size_t pad = ((size_t)n + 3) & ~(size_t)3;
        if (x->pos + pad > x->len) x->bad = 1;
        else {
            const uint8_t *s = x->in + x->pos; x->pos += pad;
            if (type == 0x0a000000u) {
                a7_xs(x, "<data>");
                for (uint32_t i = 0; i < n; i += 3) {
                    uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < n ? (uint32_t)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
                    char q[4] = { b64[v >> 18], b64[(v >> 12) & 63], i + 1 < n ? b64[(v >> 6) & 63] : '=', i + 2 < n ? b64[v & 63] : '=' };
                    a7_xput(x, q, 4);
                }
                a7_xs(x, "</data>");
            } else {
                uint32_t m = type == 0x08000000u && n ? n - 1 : n;   /* a symbol's length counts its NUL */
                const char *tag = as_key ? "key" : "string";
                a7_xs(x, "<"); a7_xs(x, tag); a7_xs(x, ">");
                a7_xtext(x, s, m);
                a7_xs(x, "</"); a7_xs(x, tag); a7_xs(x, ">");
            }
        }
    } else x->bad = 1;
    x->depth--;
    return end;
}
/* 1 and a NUL-terminated XML in out; 0 when in is not that format or out is too small. */
static inline int a7_bin2xml(const uint8_t *in, size_t len, char *out, size_t cap, struct a7_x *x)
{
    if (len < 8 || a7_r32(in, 0) != 0x000000d3u) return 0;   /* kOSSerializeBinarySignature */
    memset(x, 0, sizeof(*x));
    x->in = in; x->len = len; x->pos = 4; x->out = out; x->cap = cap;
    a7_xobject(x, 0);
    if (x->bad) return 0;
    out[x->n] = 0;
    return 1;
}
#endif
