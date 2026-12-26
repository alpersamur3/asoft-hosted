// SPDX-License-Identifier: MIT
// Host test of visionOS's Digital Crown: OneiOSCrown.inc (mode, the descriptor's bytes, the reports and their signs) and
// the transport's part in OneiOSSideKeys.inc (the key code 0x2e7 goes to the crown's sink). kernel/tests/host.sh.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t event_t_stub;
typedef uint64_t event_t;
static uint64_t mach_absolute_time(void) { return 1; }
static void thread_wakeup(event_t e) { (void)e; }
static bool input_bit(const uint8_t *bits, unsigned size, unsigned bit) {
    return bit / 8 < size && (bits[bit / 8] >> (bit % 8) & 1);
}

#include "OneiOSSideKeys.inc"
#include "OneiOSCrown.inc"

static unsigned checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static int32_t got_sum, got_last;
static unsigned got_calls, got_buttons;
static void sink(void *context, int32_t steps) { (void)context; got_sum += steps; got_last = steps; got_calls++; }
static void buttons(void *context, uint32_t mask) { (void)context; (void)mask; got_buttons++; }

int main(void) {
    CHECK(oneios_crown_wanted(false, 0, true) && !oneios_crown_wanted(false, 0, false));
    CHECK(!oneios_crown_wanted(true, 0, true) && oneios_crown_wanted(true, 1, false) && oneios_crown_wanted(true, 7, true));

    static const uint8_t bytes[] = {0x06, 0x0b, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x05, 0x01, 0x09, 0x38,
                                    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xc0};
    CHECK(sizeof(oneios_crown_descriptor) == sizeof(bytes) && !memcmp(oneios_crown_descriptor, bytes, sizeof(bytes)));
    CHECK(ONEIOS_CROWN_USAGE_PAGE == 0xff0b && ONEIOS_CROWN_USAGE == 1);

    struct oneios_crown_queue q = {0};
    uint8_t r[ONEIOS_CROWN_REPORT];
    CHECK(!oneios_crown_pop(&q, r) && !oneios_crown_push(&q, 0));
    CHECK(oneios_crown_push(&q, 12) && oneios_crown_pop(&q, r) && r[0] == 0x0c && !oneios_crown_pop(&q, r));     // up
    CHECK(oneios_crown_push(&q, -12) && oneios_crown_pop(&q, r) && r[0] == 0xf4 && !oneios_crown_pop(&q, r));    // down
    CHECK(oneios_crown_push(&q, 300));
    CHECK(oneios_crown_pop(&q, r) && r[0] == 127 && oneios_crown_pop(&q, r) && r[0] == 127 && oneios_crown_pop(&q, r) &&
          r[0] == 46 && !oneios_crown_pop(&q, r));
    CHECK(oneios_crown_push(&q, -128) && oneios_crown_pop(&q, r) && r[0] == 0x81 && oneios_crown_pop(&q, r) && r[0] == 0xff);
    CHECK(oneios_crown_push(&q, 12) && !oneios_crown_push(&q, -12));                            // taken back before it left
    CHECK(oneios_crown_push(&q, INT32_MAX) && q.pending == ONEIOS_CROWN_PENDING_MAX);
    CHECK(oneios_crown_push(&q, INT32_MIN) && q.pending == -ONEIOS_CROWN_PENDING_MAX);

    // The transport: the crown's code is taken with its value as it is, with or without a sink; no button state comes of it.
    native_buttons_set_sink(buttons, NULL);
    CHECK(oneios_side_key(0x2e7, 12) && got_calls == 0);                                        // no crown device: dropped
    oneios_crown_set_sink(sink, NULL);
    CHECK(oneios_side_key(0x2e7, 12) && got_last == 12);
    CHECK(oneios_side_key(0x2e7, 2) && got_last == 2);                                          // 2 is a count, not a repeat
    CHECK(oneios_side_key(0x2e7, -36) && got_last == -36 && got_sum == -22 && got_calls == 3);
    CHECK(got_buttons == 0 && oneios_buttons_mask == 0 && oneios_hid_button_reports == 0);
    CHECK(oneios_side_key(ONEIOS_KEY_HOMEPAGE, 1) && got_buttons == 1 && got_calls == 3);       // the press is still Home
    CHECK(!oneios_side_key(0x2e8, 1) && !oneios_has_side_keys((const uint8_t *)"", 0));

    printf("%u checks, %u failed\n", checks, failed);
    return failed ? 1 : 0;
}
