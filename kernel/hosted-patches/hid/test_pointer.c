// SPDX-License-Identifier: MIT
// Host test of the hovering pointer: OneiOSPointer.inc (which device is taken, its frames) with the transport's parts
// stubbed, and OneiOSPointerQueue.inc (mode, motion, queue). kernel/tests/host.sh.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DROIDVM_INPUT_DEVICES 8
enum { EV_KEY = 1, EV_ABS = 3, ABS_X = 0, BTN_LEFT = 0x110, CFG_EV_BITS = 0x11 };
struct droidvm_input { unsigned index; uint8_t rel[4]; };
struct droidvm_input_event { uint16_t type, code; int32_t value; };
static volatile uint32_t oneios_pointer_wanted, oneios_pointer_found;

static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {
    return bit / 8 < size && (bits[bit / 8] >> (bit % 8) & 1);
}
static unsigned input_config(struct droidvm_input *d, uint8_t select, uint8_t sub, void *out, unsigned size) {
    (void)select;
    (void)sub;
    memcpy(out, d->rel, size < 4 ? size : 4);
    return 4;
}
static bool input_axis(const struct droidvm_input *d, uint8_t axis, int32_t *min, int32_t *span) {
    (void)d;
    (void)axis;
    *min = 0;
    *span = 32768;
    return true;
}

#include "OneiOSPointer.inc"
#include "OneiOSPointerQueue.inc"

static unsigned checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static void set(uint8_t *bits, unsigned bit) { bits[bit / 8] |= (uint8_t)(1u << (bit % 8)); }

static struct { int32_t x, y, wheel; uint8_t buttons; unsigned frames; } got;
static void sink(void *context, int32_t x, int32_t y, uint8_t buttons, int32_t wheel) {
    (void)context;
    got.x = x, got.y = y, got.buttons = buttons, got.wheel = wheel, got.frames++;
}

static int16_t dx_of(const uint8_t *r) { return (int16_t)(r[1] | r[2] << 8); }
static int16_t dy_of(const uint8_t *r) { return (int16_t)(r[3] | r[4] << 8); }

static void transport(void) {
    struct droidvm_input d = {.index = 1};
    uint8_t abs[8] = {0}, keys[64] = {0};
    set(abs, ONEIOS_ABS_RX), set(abs, ONEIOS_ABS_RY), set(keys, BTN_LEFT), set(d.rel, ONEIOS_REL_WHEEL);
    oneios_pointer_wanted = 0;
    CHECK(!oneios_is_pointer(&d, abs, 8, keys, 64) && !oneios_pointer_found);   // off: left alone
    oneios_pointer_wanted = 1;
    uint8_t touch[8] = {0};
    memcpy(touch, abs, 8);
    set(touch, ABS_X);
    CHECK(!oneios_is_pointer(&d, touch, 8, keys, 64));                          // ABS_X: not this device
    struct droidvm_input nowheel = {.index = 2};
    CHECK(!oneios_is_pointer(&nowheel, abs, 8, keys, 64));
    CHECK(oneios_is_pointer(&d, abs, 8, keys, 64) && oneios_pointer_found);

    const struct droidvm_input_event ev[] = {{EV_ABS, ONEIOS_ABS_RX, 100}, {EV_ABS, ONEIOS_ABS_RY, 32767},
        {EV_KEY, BTN_LEFT, 1}, {EV_KEY, BTN_LEFT + 2, 1}, {ONEIOS_EV_REL, ONEIOS_REL_WHEEL, -2},
        {ONEIOS_EV_REL, ONEIOS_REL_WHEEL, -1}};
    for (unsigned i = 0; i < 6; ++i) CHECK(!oneios_pointer_event(&d, &ev[i]));
    oneios_pointer_publish(&d);                                                 // no sink yet: the wheel is dropped
    CHECK(got.frames == 0);
    oneios_pointer_set_sink(sink, 0);
    oneios_pointer_publish(&d);
    CHECK(got.frames == 1 && got.x == 100 && got.y == 32767 && got.buttons == 5 && got.wheel == 0);
}

static void queue(void) {
    CHECK(oneios_pointer_mode(false, 0, true) == ONEIOS_POINTER_OFF);
    CHECK(oneios_pointer_mode(true, 1, true) == ONEIOS_POINTER_AT_FIRST_EVENT);
    CHECK(oneios_pointer_mode(true, 2, true) == ONEIOS_POINTER_AT_START);
    CHECK(oneios_pointer_mode(false, 0, false) == ONEIOS_POINTER_OFF);
    CHECK(oneios_pointer_mode(true, 0, true) == ONEIOS_POINTER_OFF);
    CHECK(oneios_pointer_mode(true, 2, false) == ONEIOS_POINTER_AT_START);
    CHECK(oneios_pointer_mode(true, 7, true) == ONEIOS_POINTER_OFF);

    struct oneios_pointer_queue q;
    uint8_t r[ONEIOS_POINTER_REPORT];
    oneios_pointer_queue_init(&q, ONEIOS_POINTER_AT_FIRST_EVENT);
    CHECK(!q.wanted);
    CHECK(!oneios_pointer_push(&q, 16383, 16383, 0, 0) && !q.wanted);           // nothing moved: no device
    CHECK(oneios_pointer_push(&q, 16383 + 3277, 16383 - 3277, 0, 0) && q.wanted);
    CHECK(oneios_pointer_pop(&q, r) && r[0] == 0 && dx_of(r) == 192 && dy_of(r) == -108 && r[5] == 0 && r[6] == 0);
    CHECK(!oneios_pointer_pop(&q, r));

    // The remainders: 1000 steps of 5 units are 5000 units = 292.9 counts across, in small steps none is lost.
    int total = 0;
    int32_t x = q.x;
    for (int i = 0; i < 1000; ++i) {
        oneios_pointer_push(&q, x += 5, q.y, 0, 0);
        while (oneios_pointer_pop(&q, r)) total += dx_of(r);
    }
    CHECK(total == 292 || total == 293);
    const int forward = total;
    total = 0;
    for (int i = 0; i < 1000; ++i) {
        oneios_pointer_push(&q, x -= 5, q.y, 0, 0);
        while (oneios_pointer_pop(&q, r)) total += dx_of(r);
    }
    CHECK(forward + total >= -1 && forward + total <= 1);                        // there and back: no drift

    // A move back to the middle is not motion; the next step counts from there.
    oneios_pointer_queue_init(&q, ONEIOS_POINTER_AT_START);
    CHECK(q.wanted);
    q.x = 30000;
    CHECK(!oneios_pointer_push(&q, 16383, q.y, 0, 0) && q.moved_back == 1);
    CHECK(oneios_pointer_push(&q, 16383 + 1707, q.y, 0, 0) && oneios_pointer_pop(&q, r) && dx_of(r) == 100);

    // Motion adds up while nobody takes it; a press keeps its own step, and so does the motion after it.
    oneios_pointer_queue_init(&q, ONEIOS_POINTER_AT_FIRST_EVENT);
    x = 16383;
    oneios_pointer_push(&q, x += 1707, 16383, 0, 0);
    oneios_pointer_push(&q, x += 1707, 16383, 0, 0);
    CHECK(q.count == 1 && q.merged == 1);
    oneios_pointer_push(&q, x, 16383, 1, 0);
    oneios_pointer_push(&q, x += 1707, 16383, 1, 0);
    oneios_pointer_push(&q, x += 1707, 16383, 1, 0);
    oneios_pointer_push(&q, x, 16383, 0, 0);
    CHECK(q.count == 4);
    CHECK(oneios_pointer_pop(&q, r) && r[0] == 0 && (dx_of(r) == 200 || dx_of(r) == 199));
    CHECK(oneios_pointer_pop(&q, r) && r[0] == 1 && dx_of(r) == 0);
    CHECK(oneios_pointer_pop(&q, r) && r[0] == 1 && (dx_of(r) == 200 || dx_of(r) == 199));
    CHECK(oneios_pointer_pop(&q, r) && r[0] == 0 && dx_of(r) == 0);
    CHECK(!oneios_pointer_pop(&q, r));

    // The wheel: up and down; sideways while the middle button is held, which the guest does not see.
    CHECK(oneios_pointer_push(&q, x, 16383, 0, 3) && oneios_pointer_pop(&q, r) && r[0] == 0 && (int8_t)r[5] == 3 && r[6] == 0);
    CHECK(!oneios_pointer_push(&q, x, 16383, 4, 0));                            // the marker alone says nothing
    CHECK(oneios_pointer_push(&q, x, 16383, 4, -2) && oneios_pointer_pop(&q, r) && r[0] == 0 && r[5] == 0 && (int8_t)r[6] == -2);
    CHECK(oneios_pointer_push(&q, x, 16383, 0, 300));
    CHECK(oneios_pointer_pop(&q, r) && (int8_t)r[5] == 127 && oneios_pointer_pop(&q, r) && (int8_t)r[5] == 127);
    CHECK(oneios_pointer_pop(&q, r) && (int8_t)r[5] == 46 && !oneios_pointer_pop(&q, r));

    // A full queue keeps the last state of the buttons.
    for (int i = 0; i < 100; ++i) oneios_pointer_push(&q, x, 16383, (uint8_t)(~i & 1), 0);
    CHECK(q.count == ONEIOS_POINTER_QUEUE);
    uint8_t last = 9;
    while (oneios_pointer_pop(&q, r)) last = r[0];
    CHECK(last == 0);
}

int main(void) {
    transport();
    queue();
    printf("hid pointer: %u checks, %u failed\n", checks, failed);
    return failed != 0;
}
