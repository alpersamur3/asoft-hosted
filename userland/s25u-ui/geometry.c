/* SPDX-License-Identifier: MIT */
#include "geometry.h"

#include <math.h>

s25u_geometry s25u_geometry_for_viewport(double width, double height)
{
    s25u_geometry out = {0};
    if (!isfinite(width) || !isfinite(height)) {
        return out;
    }
    double short_edge = fmin(width, height);
    double long_edge = fmax(width, height);
    bool qhd = fabs(short_edge - 480.0) <= 2.0 && fabs(long_edge - 1040.0) <= 2.0;
    bool pm = fabs(short_edge - 440.0) <= 2.0 &&
        (fabs(long_edge - 2860.0 / 3.0) <= 2.5 || fabs(long_edge - 956.0) <= 2.0);
    bool fhd = fabs(short_edge - 360.0) <= 2.0 && fabs(long_edge - 780.0) <= 2.0;
    if (!qhd && !pm && !fhd) {
        return out;
    }

    out.supported = true;
    out.portrait = height > width;
    if (!out.portrait) {
        double side = qhd ? 46.0 : (pm ? 42.0 : 34.0);
        out.dock = (s25u_dock_insets){side, side, 21.0};
        return out;
    }

    /* Measurements from the fork's SM-S938U: 23 pt lens ring at QHD+,
     * with top edge at 6.7 pt. The measured smaller tiers scale the ring. */
    double ratio = qhd ? 1.0 : (pm ? 440.0 / 480.0 : 0.75);
    double diameter = 23.0 * ratio;
    out.cutout = (s25u_rect){(width - diameter) * 0.5, 6.7 * ratio, diameter, diameter};

    double pill_width = fhd ? 112.0 : 120.0;
    out.compact_pill = (s25u_rect){(width - pill_width) * 0.5,
        qhd ? 4.5 : (pm ? 4.0 : 3.0), pill_width, fhd ? 32.0 : 34.0};
    out.pill_min_top = fhd ? 3.0 : 3.5;
    double side = qhd ? 19.0 : (pm ? 18.0 : 16.0);
    out.dock = (s25u_dock_insets){side, side, qhd ? 26.0 : (pm ? 24.0 : 22.0)};
    return out;
}

double s25u_pill_raise(const s25u_geometry *geometry, double pill_top)
{
    if (!geometry || !geometry->supported || !geometry->portrait || !isfinite(pill_top)) {
        return 0.0;
    }
    return fmax(0.0, fmin(pill_top - geometry->compact_pill.y, pill_top - geometry->pill_min_top));
}

bool s25u_clamp_dock(s25u_rect *control, double width, double height, s25u_dock_insets insets)
{
    if (!control || !isfinite(width) || !isfinite(height) ||
        !isfinite(control->x) || !isfinite(control->y) ||
        !isfinite(control->width) || !isfinite(control->height) ||
        !isfinite(insets.left) || !isfinite(insets.right) || !isfinite(insets.bottom) ||
        control->width <= 0.0 || control->height <= 0.0 ||
        insets.left < 0.0 || insets.right < 0.0 || insets.bottom < 0.0) {
        return false;
    }

    double max_x = width - insets.right - control->width;
    double max_y = height - insets.bottom - control->height;
    if (max_x < insets.left || max_y < 0.0) {
        return false;
    }

    control->x = fmax(insets.left, fmin(control->x, max_x));
    control->y = fmax(0.0, fmin(control->y, max_y));
    return true;
}
