/* SPDX-License-Identifier: MIT */
#include "../geometry.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static bool close_to(double a, double b)
{
    return fabs(a - b) < 1e-6;
}

int main(void)
{
    const double widths[] = {480.0, 440.0, 440.0, 360.0};
    const double heights[] = {1040.0, 2860.0 / 3.0, 956.0, 780.0};
    const double expected_top[] = {4.5, 4.0, 4.0, 3.0};
    for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        const s25u_geometry p = s25u_geometry_for_viewport(widths[i], heights[i]);
        assert(p.supported && p.portrait);
        assert(close_to(p.compact_pill.y, expected_top[i]));
        assert(close_to(p.cutout.x + p.cutout.width / 2.0, widths[i] / 2.0));
        assert(p.cutout.y - p.compact_pill.y >= 2.0);
        assert(p.compact_pill.y + p.compact_pill.height - p.cutout.y - p.cutout.height >= 4.0);
        /* Keep the lens ring between the capsule's rounded endcaps. */
        double radius = p.compact_pill.height / 2.0;
        assert(p.compact_pill.x + radius < p.cutout.x);
        assert(p.compact_pill.x + p.compact_pill.width - radius > p.cutout.x + p.cutout.width);
        assert(close_to(s25u_pill_raise(&p, 14.0), 14.0 - expected_top[i]));
        assert(close_to(s25u_pill_raise(&p, 2.0), 0.0));

        const s25u_geometry l = s25u_geometry_for_viewport(heights[i], widths[i]);
        assert(l.supported && !l.portrait);
        assert(close_to(s25u_pill_raise(&l, 14.0), 0.0));
        double width = heights[i];
        s25u_rect left = {8.0, 20.0, 44.0, 44.0};
        s25u_rect right = {width - 43.0, 20.0, 44.0, 44.0};
        assert(s25u_clamp_dock(&left, width, 75.0, l.dock));
        assert(s25u_clamp_dock(&right, width, 75.0, l.dock));
        assert(close_to(left.x, l.dock.left));
        assert(close_to(right.x + right.width, width - l.dock.right));
        assert(close_to(left.y, 75.0 - 44.0 - l.dock.bottom));
        assert(close_to(right.y, left.y));
        assert(close_to(left.height, 44.0) && close_to(right.width, 44.0));
    }

    const s25u_geometry p = s25u_geometry_for_viewport(440.0, 2860.0 / 3.0);
    s25u_rect interior = {24.0, 4.0, 44.0, 44.0};
    assert(s25u_clamp_dock(&interior, 440.0, 75.0, p.dock));
    assert(close_to(interior.x, 24.0) && close_to(interior.y, 4.0));
    assert(!s25u_clamp_dock(&interior, 70.0, 75.0, p.dock));
    assert(!s25u_clamp_dock(&interior, 440.0, 60.0, p.dock));
    assert(!s25u_clamp_dock(&interior, NAN, 75.0, p.dock));
    assert(close_to(interior.x, 24.0) && close_to(interior.y, 4.0));
    assert(!s25u_geometry_for_viewport(393.0, 852.0).supported);
    assert(!s25u_geometry_for_viewport(INFINITY, 1040.0).supported);
    assert(close_to(s25u_pill_raise(NULL, 14.0), 0.0));
    assert(close_to(s25u_pill_raise(&p, NAN), 0.0));
    puts("S25 Ultra geometry tests passed");
    return 0;
}
