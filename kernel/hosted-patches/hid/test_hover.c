// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of OneiOSHover.inc.
#include <stdio.h>
#include "OneiOSHover.inc"

static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

int main(void) {
    // the mark: set by a negative pressure only, cleared by 0 or more and by a new tracking id
    CHECK(oneios_hover_mark(0, ONEIOS_HOVER_PRESSURE_CODE, -1, 0) == 1);
    CHECK(oneios_hover_mark(0, ONEIOS_HOVER_PRESSURE_CODE, -2, 0) == 1);
    CHECK(oneios_hover_mark(1, ONEIOS_HOVER_PRESSURE_CODE, 0, 0) == 0);
    CHECK(oneios_hover_mark(1, ONEIOS_HOVER_PRESSURE_CODE, 255, 0) == 0);
    CHECK(oneios_hover_mark(1, 0x39, 7, 1) == 0);
    CHECK(oneios_hover_mark(1, 0x39, -1, 1) == 0);
    CHECK(oneios_hover_mark(1, 0x35, -5, 0) == 1);   // a position leaves it
    CHECK(oneios_hover_mark(0, 0x36, -5, 0) == 0);
    // the finger byte: as before k20 without the In Range bit
    CHECK(oneios_finger_byte(0, 0) == 3);
    CHECK(oneios_finger_byte(1, 0) == 3);
    CHECK(oneios_finger_byte(0, 1) == 7);
    CHECK(oneios_finger_byte(1, 1) == 6);
    CHECK((oneios_finger_byte(1, 1) & 1) == 0);   // a hovering contact never touches
    printf("hover: %d/%d\n", checks - fails, checks);
    return fails != 0;
}
