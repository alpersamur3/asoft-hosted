// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASoftware, hosted macOS: the pixel work of the scaler service (ASoftwareScaler.cpp). No kernel headers, so that the
// same code builds and is timed on a PC (test-scaler.cpp).
#pragma once
#include <stdint.h>

namespace asoft_scaler {

enum Fmt : uint32_t { fmtNone = 0, fmtBGRA = 1, fmtHalf = 2 };

struct Image { uint8_t *base; uint32_t width, height, stride; Fmt fmt; };
struct Axis { int32_t i0, i1; uint32_t w; };
struct Box16 { int64_t x, y, w, h; };                 // a source rectangle in 16.16 fixed point
struct Box { int32_t x, y, w, h; };                   // a destination rectangle in pixels
struct Tables {
    const uint8_t *code;                              // 32768 entries: the 8-bit code of a positive half bit pattern
    const uint16_t *half;                             // 256 entries: the smallest half that reaches each code
};

inline uint32_t rd32(const uint8_t *p, unsigned o) { uint32_t v; __builtin_memcpy(&v, p + o, 4); return v; }
inline uint64_t rd64(const uint8_t *p, unsigned o) { uint64_t v; __builtin_memcpy(&v, p + o, 8); return v; }

inline Fmt formatOf(uint32_t format, uint32_t planes)
{
    if (format == 0x42475241 && !planes) return fmtBGRA;          // 'BGRA'
    if (format == 0x26424741 && planes <= 1) return fmtBGRA;      // '&BGA': lossless-compressed spelling, plain rows here
    if (format == 0x52476841 && !planes) return fmtHalf;          // 'RGhA'
    return fmtNone;
}

// The two tables from the display driver's thresholds (NativeHalfCodes.h: the half from which each code 1..255 starts).
inline void buildTables(const uint16_t *thresholds, uint8_t *code, uint16_t *half)
{
    unsigned c = 0;
    for (unsigned bits = 0; bits < 32768; ++bits) {
        while (c < 255 && bits >= thresholds[c]) ++c;
        code[bits] = (bits >= 0x7c00) ? (bits == 0x7c00 ? 255 : 0) : uint8_t(c);
    }
    half[0] = 0;
    for (unsigned k = 1; k < 256; ++k) half[k] = thresholds[k - 1];
}

inline uint32_t fromHalf(const Tables &t, const uint8_t *p)        // RGBA half -> 0xAARRGGBB, opaque
{
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    const uint32_t r = uint32_t(v) & 0xffff, g = uint32_t(v >> 16) & 0xffff, b = uint32_t(v >> 32) & 0xffff;
    const uint32_t rv = (r & 0x8000) ? 0 : t.code[r], gv = (g & 0x8000) ? 0 : t.code[g], bv = (b & 0x8000) ? 0 : t.code[b];
    return 0xff000000u | (rv << 16) | (gv << 8) | bv;
}

inline void toHalf(const Tables &t, uint8_t *p, uint32_t argb)
{
    const uint64_t v = uint64_t(t.half[(argb >> 16) & 0xff]) | uint64_t(t.half[(argb >> 8) & 0xff]) << 16 |
                       uint64_t(t.half[argb & 0xff]) << 32 | uint64_t(0x3c00) << 48;
    __builtin_memcpy(p, &v, 8);
}

inline uint32_t lerp8(uint32_t a, uint32_t b, uint32_t w)       // w 0..255 of b
{
    const uint32_t iw = 256 - w;
    const uint32_t ag = ((a >> 8) & 0x00ff00ff) * iw + ((b >> 8) & 0x00ff00ff) * w;
    const uint32_t rb = ((a & 0x00ff00ff) * iw + (b & 0x00ff00ff) * w) >> 8;
    return (ag & 0xff00ff00) | (rb & 0x00ff00ff);
}

// A request's rectangles. An all-zero rectangle is the whole surface: TransformSurface without a dictionary leaves both
// zero (prepareTransformRectangles copies nothing), which is what QuartzCore's mirroring sends.
inline void rectangles(const uint8_t *req, const Image &src, const Image &dst, Box16 *s, Box *d)
{
    *s = { int64_t(rd64(req, 0x28)), int64_t(rd64(req, 0x30)), int64_t(rd64(req, 0x38)), int64_t(rd64(req, 0x40)) };
    if (!s->w && !s->h) *s = { 0, 0, int64_t(src.width) << 16, int64_t(src.height) << 16 };
    *d = { int32_t(rd32(req, 0x60)), int32_t(rd32(req, 0x64)), int32_t(rd32(req, 0x68)), int32_t(rd32(req, 0x6c)) };
    if (!d->w && !d->h) *d = { 0, 0, int32_t(dst.width), int32_t(dst.height) };
}

// One axis of the copy: for each destination index the two source indices and the weight of the second (0..255).
inline void axis(Axis *out, int len, int64_t start, int64_t span, bool flip, int32_t maxIndex)
{
    int32_t first = int32_t(start >> 16);
    int32_t last = int32_t((start + span + 0xffff) >> 16) - 1;
    if (first < 0) first = 0;
    if (last > maxIndex) last = maxIndex;
    if (last < first) last = first;
    for (int u = 0; u < len; ++u) {
        const int f = flip ? len - 1 - u : u;
        int64_t pos = start + ((int64_t(2 * f + 1) * span) / (2 * int64_t(len))) - 0x8000;
        if (pos < (int64_t(first) << 16)) pos = int64_t(first) << 16;
        if (pos > (int64_t(last) << 16)) pos = int64_t(last) << 16;
        const int32_t i0 = int32_t(pos >> 16);
        out[u].i0 = i0;
        out[u].i1 = i0 + 1 > last ? last : i0 + 1;
        out[u].w = uint32_t(pos & 0xffff) >> 8;
    }
}

inline unsigned bytesOf(const Image &i) { return i.fmt == fmtHalf ? 8 : 4; }

inline void fill(const Image &dst, const Tables &t, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > int32_t(dst.width)) w = int32_t(dst.width) - x;
    if (y + h > int32_t(dst.height)) h = int32_t(dst.height) - y;
    if (w <= 0 || h <= 0) return;
    for (int32_t row = 0; row < h; ++row) {
        uint8_t *p = dst.base + uint64_t(y + row) * dst.stride + uint64_t(x) * bytesOf(dst);
        if (dst.fmt == fmtHalf) {
            uint8_t one[8];
            toHalf(t, one, argb);
            for (int32_t col = 0; col < w; ++col) __builtin_memcpy(p + col * 8, one, 8);
        } else {
            uint32_t *q = reinterpret_cast<uint32_t *>(p);
            for (int32_t col = 0; col < w; ++col) q[col] = argb;
        }
    }
}

// Half-float pixels (RGBA, 8 bytes) as vectors: the mirroring's surfaces are 'RGhA' on both sides, filtered as they are
// (the values are the display's linear light, so that is also the right space to blend in), with no code table.
typedef float F4 __attribute__((vector_size(16)));
typedef _Float16 H4 __attribute__((vector_size(8)));
inline F4 loadHalf(const uint8_t *p) { H4 h; __builtin_memcpy(&h, p, 8); return __builtin_convertvector(h, F4); }
inline void storeHalf(uint8_t *p, F4 v)
{
    v[3] = 1.0f;                                      // opaque, as the 8-bit path writes
    const H4 h = __builtin_convertvector(v, H4);
    __builtin_memcpy(p, &h, 8);
}

// Columns [u0,u1) of rows [v0,v1), no turn, both surfaces of one format: the whole pixels copied (nearest), or half floats
// blended bilinearly. false: not one of these cases.
inline bool scaleSame(const Image &src, const Image &dst, int32_t dx, int32_t dy, int32_t u0, int32_t u1, int32_t v0, int32_t v1,
                      bool nearest, const Axis *uAxis, const Axis *vAxis)
{
    if (src.fmt != dst.fmt || (!nearest && src.fmt != fmtHalf)) return false;
    const unsigned b = bytesOf(src);
    for (int32_t v = v0; v < v1; ++v) {
        uint8_t *out = dst.base + uint64_t(dy + v) * dst.stride + uint64_t(dx + u0) * b;
        const Axis &ay = vAxis[v];
        const uint8_t *r0 = src.base + uint64_t(ay.i0) * src.stride, *r1 = src.base + uint64_t(ay.i1) * src.stride;
        if (nearest) {
            const uint8_t *row = ay.w < 128 ? r0 : r1;
            if (b == 8) {
                for (int32_t u = u0; u < u1; ++u, out += 8)
                    __builtin_memcpy(out, row + uint64_t(uAxis[u].w < 128 ? uAxis[u].i0 : uAxis[u].i1) * 8, 8);
            } else {
                for (int32_t u = u0; u < u1; ++u, out += 4)
                    __builtin_memcpy(out, row + uint64_t(uAxis[u].w < 128 ? uAxis[u].i0 : uAxis[u].i1) * 4, 4);
            }
            continue;
        }
        const float wy = float(ay.w) * (1.0f / 256.0f);
        const bool one = !ay.w || r1 == r0;
        for (int32_t u = u0; u < u1; ++u, out += 8) {
            const Axis &ax = uAxis[u];
            const float wx = float(ax.w) * (1.0f / 256.0f);
            const uint64_t a0 = uint64_t(ax.i0) * 8, a1 = uint64_t(ax.i1) * 8;
            F4 top = loadHalf(r0 + a0);
            top += (loadHalf(r0 + a1) - top) * wx;
            if (!one) {
                F4 bottom = loadHalf(r1 + a0);
                bottom += (loadHalf(r1 + a1) - bottom) * wx;
                top += (bottom - top) * wy;
            }
            storeHalf(out, top);
        }
    }
    return true;
}

// A copy worked out once: where it goes and the rows and columns that lie inside the destination. Its rows can then be
// done in pieces, on several threads (the two axis arrays are only read).
struct Plan {
    int32_t dx, dy, u0, u1, v0, v1;
    bool transpose, nearest;
};

// The source rectangle s of src into the destination rectangle d of dst. transform: bit 0 flips columns, bit 1 flips
// rows, bit 2 swaps the axes. uAxis and vAxis have maxDim entries. false: a rectangle that cannot be copied.
inline bool plan(const Image &src, const Image &dst, const Box16 &s, const Box &d, unsigned transform, bool nearest,
                 Axis *uAxis, Axis *vAxis, int32_t maxDim, Plan *p)
{
    const int32_t dx = d.x, dy = d.y, dw = d.w, dh = d.h;
    if (s.w <= 0 || s.h <= 0 || dw <= 0 || dh <= 0 || dw > maxDim || dh > maxDim) return false;
    const bool flipX = transform & 1, flipY = transform & 2, transpose = transform & 4;
    // Destination columns u map to source X (or Y when transposed), rows v to the other axis.
    axis(uAxis, dw, transpose ? s.y : s.x, transpose ? s.h : s.w, flipX, int32_t(transpose ? src.height : src.width) - 1);
    axis(vAxis, dh, transpose ? s.x : s.y, transpose ? s.w : s.h, flipY, int32_t(transpose ? src.width : src.height) - 1);
    int32_t u0 = 0, u1 = dw, v0 = 0, v1 = dh;
    if (dx < 0) u0 = -dx;
    if (dy < 0) v0 = -dy;
    if (dx + u1 > int32_t(dst.width)) u1 = int32_t(dst.width) - dx;
    if (dy + v1 > int32_t(dst.height)) v1 = int32_t(dst.height) - dy;
    *p = { dx, dy, u0, u1 < u0 ? u0 : u1, v0, v1 < v0 ? v0 : v1, transpose, nearest };
    return true;
}

// The source rows [*a,*b) that the destination rows [first,limit) of a plan read (not for a transposed copy, which reads
// every row of its rectangle). The row axis goes one way, so the ends give the range.
inline void sourceRows(const Axis *vAxis, int32_t first, int32_t limit, int32_t *a, int32_t *b)
{
    const Axis &top = vAxis[first], &bottom = vAxis[limit - 1];
    *a = top.i0 < bottom.i0 ? top.i0 : bottom.i0;
    *b = (top.i1 > bottom.i1 ? top.i1 : bottom.i1) + 1;
}

// The plan's destination rows [first,limit), inside [v0,v1).
inline void rows(const Image &src, const Image &dst, const Tables &t, const Plan &p, const Axis *uAxis, const Axis *vAxis,
                 int32_t first, int32_t limit)
{
    const int32_t dx = p.dx, dy = p.dy, u0 = p.u0, u1 = p.u1;
    const bool nearest = p.nearest;
    const int32_t v0 = first > p.v0 ? first : p.v0, v1 = limit < p.v1 ? limit : p.v1;
    const unsigned sb = bytesOf(src), db = bytesOf(dst);
    const uint8_t *sbase = src.base;
    const uint32_t sstride = src.stride;
    auto load = [&](const uint8_t *row, int32_t x) -> uint32_t {
        const uint8_t *p = row + uint64_t(x) * sb;
        if (sb == 8) return fromHalf(t, p);
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
        return v;
    };
    auto store = [&](uint8_t *out, uint32_t px) {
        if (db == 8) toHalf(t, out, px);
        else __builtin_memcpy(out, &px, 4);
    };
    if (!p.transpose && scaleSame(src, dst, dx, dy, u0, u1, v0, v1, nearest, uAxis, vAxis)) return;
    if (!p.transpose) {
        // The picture as it is (no turn): the vertical position and weight are the row's, hoisted out of the pixel loop.
        for (int32_t v = v0; v < v1; ++v) {
            uint8_t *out = dst.base + uint64_t(dy + v) * dst.stride + uint64_t(dx + u0) * db;
            const Axis &ay = vAxis[v];
            const uint8_t *r0 = sbase + uint64_t(ay.i0) * sstride, *r1 = sbase + uint64_t(ay.i1) * sstride;
            for (int32_t u = u0; u < u1; ++u, out += db) {
                const Axis &ax = uAxis[u];
                uint32_t px;
                if (nearest) {
                    px = load(ay.w < 128 ? r0 : r1, ax.w < 128 ? ax.i0 : ax.i1);
                } else {
                    const uint32_t top = lerp8(load(r0, ax.i0), load(r0, ax.i1), ax.w);
                    px = (ay.w && r1 != r0) ? lerp8(top, lerp8(load(r1, ax.i0), load(r1, ax.i1), ax.w), ay.w) : top;
                }
                store(out, px);
            }
        }
        return;
    }
    for (int32_t v = v0; v < v1; ++v) {
        uint8_t *out = dst.base + uint64_t(dy + v) * dst.stride + uint64_t(dx + u0) * db;
        for (int32_t u = u0; u < u1; ++u, out += db) {
            const Axis &ax = vAxis[v];                 // source X
            const Axis &ay = uAxis[u];                 // source Y
            const uint8_t *r0 = sbase + uint64_t(ay.i0) * sstride, *r1 = sbase + uint64_t(ay.i1) * sstride;
            uint32_t px;
            if (nearest) {
                px = load(ay.w < 128 ? r0 : r1, ax.w < 128 ? ax.i0 : ax.i1);
            } else {
                const uint32_t top = lerp8(load(r0, ax.i0), load(r0, ax.i1), ax.w);
                px = (ay.w && r1 != r0) ? lerp8(top, lerp8(load(r1, ax.i0), load(r1, ax.i1), ax.w), ay.w) : top;
            }
            store(out, px);
        }
    }
}

// The whole copy in one piece.
inline bool scale(const Image &src, const Image &dst, const Tables &t, const Box16 &s, const Box &d, unsigned transform,
                  bool nearest, Axis *uAxis, Axis *vAxis, int32_t maxDim)
{
    Plan p;
    if (!plan(src, dst, s, d, transform, nearest, uAxis, vAxis, maxDim, &p)) return false;
    rows(src, dst, t, p, uAxis, vAxis, p.v0, p.v1);
    return true;
}

}   // namespace asoft_scaler
