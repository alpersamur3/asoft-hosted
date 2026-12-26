// SPDX-License-Identifier: MIT
// Host test of OneiOSSideKeys.inc's live head pose: the four keys collected into one sample, out-of-order ones dropped, the
// wake, the side keys unchanged. The file's kernel parts are stubbed.
//   cc -std=c11 -Wall -Wextra -Werror test_headpose.c -o /tmp/t && /tmp/t
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void *event_t;
static uint64_t now_ticks;
static uint64_t mach_absolute_time(void) { return now_ticks; }
static unsigned wakes;
static event_t woken;
static void thread_wakeup(event_t e) { woken = e; wakes++; }
static bool input_bit(const uint8_t *bits, unsigned size, unsigned n) { return n / 8 < size && (bits[n / 8] >> (n % 8) & 1); }

#include "OneiOSSideKeys.inc"

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static bool key(unsigned n, int32_t value) { return oneios_side_key(0x2e0 + n, value); }
static void pose(int32_t w, int32_t x, int32_t y, int32_t z) { key(0, w); key(1, x); key(2, y); key(3, z); }
static int32_t want_position[3];             // 0 for a pose without a position
static bool sample(uint32_t want_seq, uint64_t want_time, int32_t w, int32_t x, int32_t y, int32_t z) {
    uint32_t seq = 0;
    int32_t q[7];
    uint64_t time = 0;
    return oneios_headpose_read(&seq, q, &time) && seq == want_seq && time == want_time && q[0] == w && q[1] == x && q[2] == y && q[3] == z &&
           q[4] == want_position[0] && q[5] == want_position[1] && q[6] == want_position[2];
}
static void position(int32_t x, int32_t y, int32_t z) { key(4, x); key(5, y); key(6, z); }
static void want(int32_t x, int32_t y, int32_t z) { want_position[0] = x; want_position[1] = y; want_position[2] = z; }

int main(void) {
    (void)oneios_has_side_keys;
    native_buttons_set_sink(NULL, NULL);
    uint32_t seq = 0;
    int32_t q[7];
    uint64_t time = 0;
    CHECK(!oneios_headpose_read(&seq, q, &time));                                   // nothing before the first
    now_ticks = 100;
    CHECK(key(0, 1) && key(1, -2) && key(2, 3));                                    // taken, not yet a sample
    CHECK(!oneios_headpose_read(&seq, q, &time) && !wakes);
    now_ticks = 200;
    CHECK(key(3, INT32_MIN));
    CHECK(wakes == 1 && woken == (event_t)(uintptr_t)&oneios_headpose_seq);
    CHECK(sample(2, 200, 1, -2, 3, INT32_MIN));                                     // the last key's time, value 0 and < 0 kept
    now_ticks = 300;
    pose(5, 0, -7, 8);
    CHECK(wakes == 2 && sample(4, 300, 5, 0, -7, 8));
    // Out of order: dropped, the last sample stays.
    now_ticks = 400;
    CHECK(key(0, 9) && key(2, 9) && key(3, 9));                                     // 1 missing
    CHECK(key(1, 9) && key(2, 9) && key(3, 9));                                     // w missing
    CHECK(key(0, 9) && key(1, 9) && key(1, 9) && key(2, 9) && key(3, 9));           // 1 twice
    CHECK(key(0, 9) && key(1, 9) && key(3, 9) && key(2, 9));                        // swapped
    CHECK(wakes == 2 && sample(4, 300, 5, 0, -7, 8));
    // A w begins again, and nothing of the broken one is left.
    key(0, 111); key(1, 111);
    pose(10, 11, 12, 13);
    CHECK(wakes == 3 && sample(6, 400, 10, 11, 12, 13));
    // Another key between them does not disturb a pose; the side keys work as before.
    key(0, 20); key(1, 21);
    CHECK(oneios_side_key(116, 1) && oneios_buttons_mask == ONEIOS_BUTTON_POWER && oneios_hid_key_events == 1);
    key(2, 22); key(3, 23);
    CHECK(sample(8, 400, 20, 21, 22, 23) && oneios_hid_key_events == 1);            // a pose is no key event
    CHECK(oneios_side_key(116, 0) && !oneios_buttons_mask);
    // The codes around the seven are not taken.
    CHECK(!oneios_side_key(0x2df, 1) && !oneios_side_key(0x2e8, 1) && !oneios_side_key(0x14a, 1));
    // With a position: seven keys, one sample; the position alone is none, and it wakes nobody.
    now_ticks = 500;
    position(65536, -98304, INT32_MIN);
    CHECK(wakes == 4 && sample(8, 400, 20, 21, 22, 23));
    pose(30, 31, 32, 33);
    want(65536, -98304, INT32_MIN);
    CHECK(wakes == 5 && sample(10, 500, 30, 31, 32, 33));
    // A pose without one after it is at 0 again.
    pose(34, 35, 36, 37);
    want(0, 0, 0);
    CHECK(wakes == 6 && sample(12, 500, 34, 35, 36, 37));
    // Broken ones are dropped whole: the last sample stays.
    key(4, 1); key(5, 2); pose(9, 9, 9, 9);                                         // no z: not a pose at 0
    CHECK(wakes == 6 && sample(12, 500, 34, 35, 36, 37));
    pose(1, 1, 1, 1);                                                               // the next one counts again
    CHECK(wakes == 7 && sample(14, 500, 1, 1, 1, 1));
    key(4, 1); key(6, 3); key(1, 1); key(2, 1); key(3, 1);                          // no y, no w
    position(7, 8, 9); key(1, 1); key(2, 1); key(3, 1);                             // the position whole, no w
    key(5, 1); key(6, 1);                                                           // a position without its x
    position(7, 8, 9); key(0, 1); key(5, 1); key(1, 1); key(2, 1); key(3, 1);       // a position's key inside the quaternion
    CHECK(wakes == 7 && sample(14, 500, 1, 1, 1, 1));
    // Nothing of a dropped position is left for a later pose; the newest of two positions counts.
    position(7, 8, 9); key(0, 1); pose(2, 3, 4, 5);
    CHECK(wakes == 8 && sample(16, 500, 2, 3, 4, 5));
    position(7, 8, 9); position(10, 11, 12); pose(6, 7, 8, 9);
    want(10, 11, 12);
    CHECK(wakes == 9 && sample(18, 500, 6, 7, 8, 9));
    // Another key between the position and the quaternion disturbs nothing.
    position(13, 14, 15);
    CHECK(oneios_side_key(116, 1) && oneios_side_key(116, 0));
    pose(16, 17, 18, 19);
    want(13, 14, 15);
    CHECK(wakes == 10 && sample(20, 500, 16, 17, 18, 19));
    // Being written (odd count): no sample.
    oneios_headpose_seq = 9;
    CHECK(!oneios_headpose_read(&seq, q, &time));
    printf("test_headpose: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
