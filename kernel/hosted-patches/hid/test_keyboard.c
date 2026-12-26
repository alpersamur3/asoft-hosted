// SPDX-License-Identifier: MIT
// Host test of OneiOSKeyboardQueue.inc: when the hardware keyboard is published and what reaches it.
//   cc -std=c11 -Wall -Wextra -Werror test_keyboard.c -o /tmp/k && /tmp/k
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "OneiOSKeyboardQueue.inc"

static unsigned checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAILED line %d: %s\n", __LINE__, #c); } } while (0)

int main(void) {
    // visionOS by the device tree's model; the mode by the boot argument
    CHECK(oneios_keyboard_visionos("RealityDevice14,1", 18));
    CHECK(!oneios_keyboard_visionos("iPhone18,2", 11));
    CHECK(!oneios_keyboard_visionos("Watch7,1", 9));
    CHECK(!oneios_keyboard_visionos("Reality", 7));
    CHECK(!oneios_keyboard_visionos(NULL, 0));
    CHECK(oneios_keyboard_mode(false, 0, true) == ONEIOS_KEYBOARD_AT_FIRST_KEY);
    CHECK(oneios_keyboard_mode(false, 0, false) == ONEIOS_KEYBOARD_OFF);
    CHECK(oneios_keyboard_mode(true, 0, true) == ONEIOS_KEYBOARD_OFF);
    CHECK(oneios_keyboard_mode(true, 1, false) == ONEIOS_KEYBOARD_AT_FIRST_KEY);
    CHECK(oneios_keyboard_mode(true, 2, false) == ONEIOS_KEYBOARD_AT_START);
    CHECK(oneios_keyboard_mode(true, 3, false) == ONEIOS_KEYBOARD_OFF);
    CHECK(oneios_keyboard_mode(true, 3, true) == ONEIOS_KEYBOARD_AT_FIRST_KEY);

    static struct oneios_keyboard_queue q;
    uint8_t out[8];
    const uint8_t up[8] = {0}, shift[8] = {0x02}, shift_a[8] = {0x02, 0, 0x04}, b[8] = {0, 0, 0x05};
    // nothing is published by releases or by a modifier alone
    CHECK(!oneios_keyboard_push(&q, up) && !q.wanted);
    CHECK(!oneios_keyboard_push(&q, shift) && !q.wanted && !q.count);
    // Shift + a as the first keys: the report with the letter carries Shift
    CHECK(oneios_keyboard_push(&q, shift_a) && q.wanted && q.count == 1);
    CHECK(oneios_keyboard_push(&q, shift) && oneios_keyboard_push(&q, up) && q.count == 3);
    CHECK(oneios_keyboard_pop(&q, out) && !memcmp(out, shift_a, 8));
    CHECK(oneios_keyboard_pop(&q, out) && !memcmp(out, shift, 8));
    CHECK(oneios_keyboard_pop(&q, out) && !memcmp(out, up, 8));
    CHECK(!oneios_keyboard_pop(&q, out));
    // once wanted, every report is kept, a modifier alone too
    CHECK(oneios_keyboard_push(&q, shift) && oneios_keyboard_pop(&q, out) && !memcmp(out, shift, 8));

    // a full queue: the oldest keep their order, the newest is replaced, the last state arrives
    for (unsigned i = 0; i < ONEIOS_KEYBOARD_QUEUE; ++i) {
        uint8_t r[8] = {0, 0, (uint8_t)(4 + i)};
        CHECK(oneios_keyboard_push(&q, r));
    }
    CHECK(q.count == ONEIOS_KEYBOARD_QUEUE && !q.merged);
    CHECK(oneios_keyboard_push(&q, b) && oneios_keyboard_push(&q, up));
    CHECK(q.count == ONEIOS_KEYBOARD_QUEUE && q.merged == 2);
    for (unsigned i = 0; i + 1 < ONEIOS_KEYBOARD_QUEUE; ++i) CHECK(oneios_keyboard_pop(&q, out) && out[2] == 4 + i);
    CHECK(oneios_keyboard_pop(&q, out) && !memcmp(out, up, 8));
    CHECK(!oneios_keyboard_pop(&q, out));

    printf("keyboard: %u checks, %u failed\n", checks, failed);
    return failed ? 1 : 0;
}
