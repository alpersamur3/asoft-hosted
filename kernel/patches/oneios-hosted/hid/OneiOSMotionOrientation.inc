// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by the staged DroidVM transport and exercised by a host C trajectory test.
struct oneios_motion_candidate {
    int32_t value;
    uint64_t since_ns, last_ns;
    bool armed;
};

static int32_t
oneios_motion_observe(struct oneios_motion_candidate *state, int32_t current, int32_t candidate,
                     const int32_t accel[3], uint64_t now_ns)
{
    // Respect the upstream angle hysteresis. Reject brief linear acceleration and noise near freefall.
    // The transport reports 256 units/g. Bound each axis before squaring.
    int64_t x = accel[0], y = accel[1], z = accel[2];
    if (candidate == current || x < -320 || x > 320 || y < -320 || y > 320 || z < -320 || z > 320) {
        state->armed = false;
        return current;
    }
    int64_t norm_sq = x * x + y * y + z * z;
    if (norm_sq < 192 * 192 || norm_sq > 320 * 320) {
        state->armed = false;
        return current;
    }

    // Two or more consecutive confident samples over 160 ms. A stopped stream or a long gap never confirms
    // a pre-suspend candidate from a single sample; 250 ms still allows the supported 5 Hz setting.
    if (!state->armed || candidate != state->value || now_ns < state->last_ns ||
        now_ns - state->last_ns > 250000000ULL) {
        *state = (struct oneios_motion_candidate){candidate, now_ns, now_ns, true};
        return current;
    }
    state->last_ns = now_ns;
    if (now_ns - state->since_ns < 160000000ULL) return current;
    state->armed = false;
    return candidate;
}
