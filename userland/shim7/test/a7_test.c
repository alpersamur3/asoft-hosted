/* Host test of a7_conv.h with synthetic records built from the derived layouts. */
#include <stdio.h>
#include <stdlib.h>
#include "../a7_conv.h"
#include "../a7_wifi.h"

static int checks, fails;
#define EQ(a, b) do { checks++; unsigned long long got_ = (unsigned long long)(a), want_ = (unsigned long long)(b); \
    if (got_ != want_) { fails++; printf("FAIL %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, got_, want_); } } while (0)

/* the driver as wifid's requests reach it: what it was asked, and an answer in its own layout */
static struct { uint32_t type, len; unsigned long request; uint8_t in[A7W_ASSOC]; int fail; uint16_t elements; } drv;
static int driver(int fd, unsigned long request, void *arg)
{
    struct a7w_req *r = arg;
    (void)fd;
    drv.request = request; drv.type = (uint32_t)r->type; drv.len = r->len;
    if (request == A7W_SET) memcpy(drv.in, r->data, r->len < sizeof(drv.in) ? r->len : sizeof(drv.in));
    if (drv.fail) return -1;
    if (request == A7W_GET && (r->type == 11 || r->type == 103)) {
        uint8_t rec[A7W_RECORD];
        for (unsigned i = 0; i < sizeof(rec); i++) rec[i] = (uint8_t)(i * 7);
        memcpy(rec + A7W_ELEMENTS_LENGTH, &drv.elements, 2);
        memcpy(r->data, rec, r->len < sizeof(rec) ? r->len : sizeof(rec));
    }
    if (request == A7W_GET && r->type == 27) { uint32_t v[2] = { 1, 300 }; memcpy(r->data, v, 8); }
    return 0;
}
static int wifi_get(int type, void *data, uint32_t len)
{
    struct a7w_req r = { "en0", type, 0, len, 0, data };
    int e = a7w_ioctl_with(driver, 3, 0xffffffffc02869c9ul, &r);        /* sign-extended, as wifid's int gives it */
    EQ((uintptr_t)r.data, (uintptr_t)data); EQ(r.len, len);
    return e;
}
static void wifi(void)
{
    static uint8_t ie[0x400 + 4];
    uint8_t rec[A7W_RECORD7 + 4], *p = ie;
    const uint16_t sizes[] = { 0, 57, 1024, 2000 };
    EQ(sizeof(struct a7w_req), 0x28);
    for (unsigned k = 0; k < 4; k++) {
        uint16_t room = 0x400, n;
        memset(rec, 0xee, sizeof(rec)); memset(ie, 0xee, sizeof(ie));
        memcpy(rec + A7W_ELEMENTS_LENGTH, &room, 2); memcpy(rec + A7W_ELEMENTS_PTR, &p, 8);
        drv.elements = sizes[k];
        EQ(wifi_get(k & 1 ? 103 : 11, rec, A7W_RECORD7), 0);
        EQ(drv.len, A7W_RECORD); EQ(drv.request, A7W_GET);
        memcpy(&n, rec + A7W_ELEMENTS_LENGTH, 2); EQ(n, sizes[k] > 1024 ? 1024 : sizes[k]);
        uint8_t *q; memcpy(&q, rec + A7W_ELEMENTS_PTR, 8); EQ((uintptr_t)q, (uintptr_t)ie);
        EQ(rec[0x60], (uint8_t)(0x60 * 7)); EQ(rec[A7W_RECORD7], 0xee);
        EQ(ie[0], n ? (uint8_t)(A7W_ELEMENTS * 7) : 0xee); EQ(ie[n], 0xee);
    }
    uint16_t room = 16, n; drv.elements = 57;                             /* a smaller buffer, and none */
    memset(ie, 0xee, sizeof(ie)); memcpy(rec + A7W_ELEMENTS_LENGTH, &room, 2);
    wifi_get(11, rec, A7W_RECORD7); memcpy(&n, rec + A7W_ELEMENTS_LENGTH, 2); EQ(n, 16); EQ(ie[16], 0xee);
    p = NULL; memcpy(rec + A7W_ELEMENTS_PTR, &p, 8);
    wifi_get(11, rec, A7W_RECORD7); memcpy(&n, rec + A7W_ELEMENTS_LENGTH, 2); EQ(n, 0);
    drv.fail = 1; memset(rec, 0x11, sizeof(rec)); EQ(wifi_get(11, rec, A7W_RECORD7), -1); EQ(rec[0], 0x11); drv.fail = 0;
    uint8_t assoc[A7W_ASSOC7], same = 0;
    for (unsigned i = 0; i < sizeof(assoc); i++) assoc[i] = (uint8_t)(i + 1);
    memset(drv.in, 0xee, sizeof(drv.in));
    struct a7w_req r = { "en0", 20, 0, sizeof(assoc), 0, assoc };
    EQ(a7w_ioctl_with(driver, 3, A7W_SET, &r), 0); EQ(drv.len, A7W_ASSOC); EQ(r.len, A7W_ASSOC7); EQ((uintptr_t)r.data, (uintptr_t)assoc);
    EQ(memcmp(drv.in, assoc, A7W_ASSOC7), 0);
    for (unsigned i = A7W_ASSOC7; i < A7W_ASSOC; i++) same |= drv.in[i];
    EQ(same, 0);
    uint32_t ch[A7W_CHANNELS7 / 4] = { 0 };
    EQ(wifi_get(27, ch, A7W_CHANNELS7), 0); EQ(ch[1], 128);
    wifi_get(19, ch, 24); EQ(drv.len, 24);                                /* any other: untouched */
}

static void surface(uint32_t planes)
{
    static uint8_t in[A7_SURF16_SIZE], record[8 + A7_SURF7_SIZE + 8];
    uint8_t *out = record + 8;                 /* iOS 7: the struct sits at record + 8 */
    uint8_t shared7[SH7_SIZE] = { 0 };
    memset(in, 0, sizeof(in)); memset(record, 0xee, sizeof(record));
    a7_w64(in, 0x00, 0x104000000ull);           /* base */
    a7_w64(in, 0x08, 0x105000000ull);           /* shared page */
    a7_w64(in, 0x10, 0xdeadbeefull);            /* iOS 16's extra word */
    a7_w32(in, 0x18, 77);                       /* id */
    a7_w32(in, 0x1c, 0x400000);
    a7_w32(in, 0x20, 640); a7_w32(in, 0x24, 1136); a7_w32(in, 0x28, 2560); a7_w32(in, 0x2c, 0x40);
    a7_w32(in, 0x30, 0x42475241); a7_w32(in, 0x34, 0x3ff000); a7_w32(in, 0x38, planes);
    a7_w16(in, 0x40, 4); in[0x42] = 1; in[0x43] = 1; a7_w32(in, 0x44, 0x400); a7_w32(in, 0x48, 9);
    for (uint32_t i = 0; i < planes && i < 20; i++) {
        uint8_t *p = in + 0x68 + i * 0x80;
        a7_w32(p, 0x00, 640 >> i); a7_w32(p, 0x04, 1136 >> i); a7_w32(p, 0x0c, 0x1000 * (i + 1));
        a7_w32(p, 0x10, 704); a7_w32(p, 0x14, 0x9000 + i); a7_w16(p, 0x18, (uint16_t)(1 + i));
        p[0x1a] = 2; p[0x1b] = 3;
    }
    a7_surface_16to7(in, out, shared7);
    uint32_t n = planes > 20 ? 20 : planes;
    /* as iOS 7's accessors read it: rec = out - 8 */
    const uint8_t *rec = record;
    EQ(a7_r64(out, 0), 0x104000000ull);
    EQ(a7_r64(rec, 0x10), (uintptr_t)shared7);
    EQ(a7_r32(rec, 0x18), 77); EQ(a7_r32(rec, 0x1c), 0x400000); EQ(a7_r32(rec, 0x20), 640);
    EQ(a7_r32(rec, 0x24), 1136); EQ(a7_r32(rec, 0x28), 2560); EQ(a7_r32(rec, 0x2c), 0x40);
    EQ(a7_r32(rec, 0x30), 0x42475241); EQ(a7_r32(rec, 0x34), 0x3ff000); EQ(a7_r32(rec, 0x38), n);
    EQ(a7_r16(rec, 0x40), 4); EQ(rec[0x42], 1); EQ(rec[0x43], 1); EQ(a7_r32(rec, 0x44), 0x400);
    EQ(a7_r32(rec, 0x48), 9);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *q = rec + 0x50 + i * 0x28;
        EQ(a7_r64(q, 0), (uintptr_t)shared7);
        EQ(a7_r32(rec, i * 0x28 + 0x58), 640 >> i);      /* GetWidthOfPlane */
        EQ(a7_r32(rec, i * 0x28 + 0x5c), 1136 >> i);     /* GetHeightOfPlane */
        EQ(a7_r32(rec, i * 0x28 + 0x64), 0x1000 * (i + 1)); /* GetBaseAddressOfPlane */
        EQ(a7_r32(rec, i * 0x28 + 0x68), 704);           /* GetBytesPerRowOfPlane */
        EQ(a7_r16(rec, i * 0x28 + 0x70), 1 + i);
        EQ(rec[i * 0x28 + 0x72], 2); EQ(rec[i * 0x28 + 0x73], 3);
        EQ(a7_r32(rec, i * 0x28 + 0x74), 9);
    }
    for (unsigned i = A7_SURF7_SIZE; i < A7_SURF7_SIZE + 8; i++) EQ(out[i], 0xee);
    a7_w64(in, 0, UINT64_MAX);
    a7_surface_16to7(in, out, shared7);
    EQ(a7_r64(out, 0), 0);
}

static void shared(void)
{
    uint8_t real[0x40] = { 0 }, s7[SH7_SIZE];
    a7_w16(real, 0x08, 5); a7_w16(real, 0x0a, 0xff); a7_w32(real, 0x0c, 1234);
    a7_w32(real, 0x18, 0); a7_w32(real, 0x1c, 2); a7_w32(real, 0x24, 3); a7_w32(real, 0x28, 0);
    a7_shared_16to7(real, s7, 0);
    EQ(a7_r32(s7, 0x00), 5); EQ(a7_r32(s7, 0x04), 0xff); EQ(a7_r32(s7, 0x08), 1234);
    EQ(a7_r32(s7, 0x0c), 2); EQ(a7_r32(s7, 0x10), 3); EQ(a7_r32(s7, 0x14), 0x4000);
    a7_shared_16to7(real, s7, 0x20000);
    EQ(a7_r32(s7, 0x14), 0x20000);
}

static void swap(void)
{
    static uint8_t in[A7_SWAP7_SIZE], out[A7_SWAP16_SIZE + 4];
    memset(in, 0, sizeof(in)); memset(out, 0xee, sizeof(out));
    a7_w64(in, 0x00, 1000); a7_w64(in, 0x10, 3000);
    a7_w32(in, 0x18, 42);
    a7_w32(in, 0x1c, 11); a7_w32(in, 0x20, 12);
    a7_w32(in, 0x24, 0);                          /* layer 2 disabled */
    for (int l = 0; l < 4; l++) {                 /* rectangles of every layer, 2 and 3 stale */
        for (int k = 0; k < 4; k++) {
            a7_w32(in, 0x2c + 16 * l + 4 * k, 100 * l + k + 1);
            a7_w32(in, 0xcc + 16 * l + 4 * k, 200 * l + k + 1);
        }
        a7_w32(in, 0x11c + 4 * l, l ? 4 : 0);
    }
    a7_w32(in, 0xac, 1); a7_w32(in, 0xb0, 0); a7_w32(in, 0xbc, 0); a7_w32(in, 0xc0, 0xbf800000);
    a7_w32(in, 0x10c, 0x80000007); a7_w32(in, 0x110, 0x80000004);
    a7_w32(in, 0x114, 0xff000000); a7_w32(in, 0x118, 0);
    a7_swap_7to16(in, out, 5);
    EQ(a7_r64(out, 0x00), 1005); EQ(a7_r64(out, 0x08), 0); EQ(a7_r64(out, 0x10), 3005);
    EQ(a7_r32(out, 0x50), 42);
    EQ(a7_r32(out, 0x54), 11); EQ(a7_r32(out, 0x58), 12); EQ(a7_r32(out, 0x5c), 0); EQ(a7_r32(out, 0x60), 0);
    for (int l = 0; l < 4; l++)
        for (int k = 0; k < 4; k++) {
            EQ(a7_r32(out, 0x64 + 16 * l + 4 * k), l < 2 ? 100 * l + k + 1 : 0);
            EQ(a7_r32(out, 0xc4 + 16 * l + 4 * k), l < 2 ? 200 * l + k + 1 : 0);
        }
    EQ(a7_r32(out, 0xa4), 1); EQ(a7_r32(out, 0xa8), 0); EQ(a7_r32(out, 0xb8), 0xbf800000);
    EQ(a7_r32(out, 0x104), 0x80000007); EQ(a7_r32(out, 0x108), 0x80000004); EQ(a7_r32(out, 0x10c), 0xff000000);
    EQ(a7_r32(out, 0x110), 0); EQ(a7_r32(out, 0x114), 0); EQ(a7_r32(out, 0x118), 4); EQ(a7_r32(out, 0x11c), 0);
    for (unsigned o = 0x124; o < A7_SWAP16_SIZE; o += 4) EQ(a7_r32(out, o), 0);
    EQ(a7_r32(out, A7_SWAP16_SIZE), 0xeeeeeeee);
    /* iOS 7's first real frame (h46): layer 0, the whole panel, its bit in the second mask = opaque, the colour not set in this swap */
    a7_w32(in, 0x20, 0); a7_w32(in, 0x10c, 1); a7_w32(in, 0x110, 1);
    a7_swap_7to16(in, out, 5);
    EQ(a7_r32(out, 0x54), 11); EQ(a7_r32(out, 0x104), 1); EQ(a7_r32(out, 0x108), 0); EQ(a7_r32(out, 0x10c), 0);
    a7_w32(in, 0x20, 12); a7_w32(in, 0x10c, 0x80000007); a7_w32(in, 0x110, 0x80000004);
    /* a video layer keeps its edge alpha */
    a7_w32(in, 0x24, 13); a7_w32(in, 0x110, 0x80000000); a7_w32(in, 0x12c, 0xffffffff);
    a7_swap_7to16(in, out, 0);
    EQ(a7_r32(out, 0x5c), 13); EQ(a7_r32(out, 0x124), 0x03ff03ff); EQ(a7_r32(out, 0x130), 0x03ff03ff);
    EQ(a7_r32(out, 0x134), 0); EQ(a7_r32(out, 0x84), 201);
}

static void osb(uint8_t *b, size_t *n, uint32_t w) { a7_w32(b, *n, w); *n += 4; }
static void binary(void)
{
    uint8_t b[256]; size_t n = 0;
    static struct a7_x x; char out[512];
    osb(b, &n, 0xd3);
    osb(b, &n, 0x81000003);                                     /* dict, 3 pairs */
    osb(b, &n, 0x08000002); memcpy(b + n, "a\0\0\0", 4); n += 4;
    osb(b, &n, 0x04000020); a7_w64(b, n, 0x1f); n += 8;
    osb(b, &n, 0x08000002); memcpy(b + n, "b\0\0\0", 4); n += 4;
    osb(b, &n, 0x02000002);                                     /* array */
    osb(b, &n, 0x09000003); memcpy(b + n, "<&>\0", 4); n += 4;
    osb(b, &n, 0x8b000001);                                     /* true, last */
    osb(b, &n, 0x08000002); memcpy(b + n, "c\0\0\0", 4); n += 4;
    osb(b, &n, 0x8a000002); memcpy(b + n, "hi\0\0", 4); n += 4; /* data, last */
    EQ(a7_bin2xml(b, n, out, sizeof(out), &x), 1);
    const char *want = "<dict><key>a</key><integer size=\"32\">0x1f</integer><key>b</key><array>"
                       "<string>&lt;&amp;&gt;</string><true/></array><key>c</key><data>aGk=</data></dict>";
    checks++; if (strcmp(out, want)) { fails++; printf("FAIL xml: %s\n", out); }
    /* a back reference (object 2 = the number) */
    n = 0; osb(b, &n, 0xd3); osb(b, &n, 0x82000002);
    osb(b, &n, 0x04000040); a7_w64(b, n, 7); n += 8;
    osb(b, &n, 0x8c000001);
    EQ(a7_bin2xml(b, n, out, sizeof(out), &x), 1);
    checks++;
    if (strcmp(out, "<array><integer size=\"64\">0x7</integer><integer size=\"64\">0x7</integer></array>")) { fails++; printf("FAIL ref: %s\n", out); }
    EQ(a7_bin2xml(b, n - 4, out, sizeof(out), &x), 0);          /* truncated */
    EQ(a7_bin2xml(b, n, out, 20, &x), 0);                       /* too small */
}

int main(void)
{
    wifi();
    surface(0); surface(2); surface(3); surface(25);
    shared(); swap(); binary();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
