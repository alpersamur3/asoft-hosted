/* wifid's Apple80211 requests on today's Wi-Fi driver (OneiOSWifi.cpp). iOS 7's wifid has IO80211-46 linked in and calls ioctl
 * itself; most requests are the same. The ones that are not:
 *   SCAN_RESULT 11, CURRENT_NETWORK 103   0x98 bytes: the fields up to 0x8b as today, then a pointer to a buffer for the information
 *                                         elements, whose size is in elements_length. Today the elements follow in the record itself.
 *   ASSOCIATE 20                          464 bytes, the start of the driver's older layout of 592
 *   SUPPORTED_CHANNELS 27                 room for 128 channels; the count may say more than were copied
 * Plain C, no system headers: test/a7_test.c runs it on the host. */
#ifndef A7_WIFI_H
#define A7_WIFI_H
#include <stdint.h>
#include <string.h>

#define A7W_SET 0x802869c8ul
#define A7W_GET 0xc02869c9ul
enum { A7W_RECORD7 = 0x98, A7W_RECORD = 1164, A7W_ELEMENTS = 0x8c, A7W_ELEMENTS_LENGTH = 0x8a, A7W_ELEMENTS_PTR = 0x90,
       A7W_ASSOC7 = 464, A7W_ASSOC = 592, A7W_CHANNELS7 = 0x608 };
struct a7w_req { char name[16]; int32_t type, val; uint32_t len, pad; void *data; };
typedef int (*a7w_call)(int fd, unsigned long request, void *arg);

static inline int a7w_ioctl_with(a7w_call call, int fd, unsigned long request, void *arg)
{
    request &= 0xffffffffu;                  /* the callers hold it as an int: 0xc02869c9 comes sign-extended */
    struct a7w_req *r = arg;
    if ((request != A7W_SET && request != A7W_GET) || !r || !r->data) return call(fd, request, arg);
    uint8_t *own = r->data;
    const uint32_t len = r->len;
    if (request == A7W_GET && (r->type == 11 || r->type == 103) && len == A7W_RECORD7) {
        uint8_t *elements;
        uint16_t room, have;
        union { uint32_t align; uint8_t b[A7W_RECORD]; } rec;
        memcpy(&elements, own + A7W_ELEMENTS_PTR, sizeof(elements));
        memcpy(&room, own + A7W_ELEMENTS_LENGTH, sizeof(room));
        memset(&rec, 0, sizeof(rec));
        r->data = rec.b; r->len = sizeof(rec);
        int e = call(fd, request, r);
        r->data = own; r->len = len;
        if (e) return e;
        memcpy(&have, rec.b + A7W_ELEMENTS_LENGTH, sizeof(have));
        if (have > A7W_RECORD - A7W_ELEMENTS) have = A7W_RECORD - A7W_ELEMENTS;
        if (have > room) have = room;
        if (!elements) have = 0;
        if (have) memcpy(elements, rec.b + A7W_ELEMENTS, have);
        memcpy(rec.b + A7W_ELEMENTS_LENGTH, &have, sizeof(have));
        memcpy(own, rec.b, A7W_ELEMENTS);    /* the pointer at 0x90 stays wifid's */
        return 0;
    }
    if (request == A7W_SET && r->type == 20 && len == A7W_ASSOC7) {
        union { uint32_t align; uint8_t b[A7W_ASSOC]; } assoc;
        memset(&assoc, 0, sizeof(assoc));
        memcpy(assoc.b, own, A7W_ASSOC7);
        r->data = assoc.b; r->len = sizeof(assoc);
        int e = call(fd, request, r);
        r->data = own; r->len = len;
        memset(&assoc, 0, sizeof(assoc));    /* it holds the key */
        __asm__ volatile("" : : "r"(&assoc) : "memory");
        return e;
    }
    int e = call(fd, request, r);
    if (!e && request == A7W_GET && r->type == 27 && len >= 8) {
        uint32_t count;
        memcpy(&count, own + 4, sizeof(count));
        if (count > (len - 8) / 12) count = (len - 8) / 12;
        memcpy(own + 4, &count, sizeof(count));
    }
    return e;
}
#endif
