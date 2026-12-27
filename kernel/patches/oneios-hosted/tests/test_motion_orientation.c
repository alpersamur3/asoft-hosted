// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "../hid/OneiOSMotionOrientation.inc"

enum { PORTRAIT = 1, LEFT = 3, RIGHT = 4 };
#define MS(n) ((uint64_t)(n) * 1000000)

int main(void)
{
    struct oneios_motion_candidate state = {0};
    const int32_t normal[3] = {0, -256, 0};
    const int32_t left[3] = {-256, 0, 0};
    const int32_t right[3] = {256, 0, 0};
    const int32_t spike[3] = {400, 0, 0};
    const int32_t near_freefall[3] = {30, 0, 0};

    // One motion spike or a sample on an ambiguous diagonal must never toggle the display.
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(0)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, PORTRAIT, normal, MS(20)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, RIGHT, spike, MS(40)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, RIGHT, near_freefall, MS(60)) == PORTRAIT);
    assert(!state.armed);

    // 150 ms reversal cannot trigger a queued animation. Switching direction restarts the dwell.
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(80)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(140)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(230)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, RIGHT, right, MS(240)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, RIGHT, right, MS(370)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, RIGHT, right, MS(400)) == RIGHT);

    // No stale commit after a stall. A legitimate 5 Hz stream can still confirm a transition.
    assert(oneios_motion_observe(&state, RIGHT, PORTRAIT, normal, MS(420)) == RIGHT);
    assert(oneios_motion_observe(&state, RIGHT, PORTRAIT, normal, MS(1000)) == RIGHT);
    assert(oneios_motion_observe(&state, RIGHT, PORTRAIT, normal, MS(1200)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(1210)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(1205)) == PORTRAIT);
    assert(oneios_motion_observe(&state, PORTRAIT, LEFT, left, MS(1365)) == LEFT);
}
