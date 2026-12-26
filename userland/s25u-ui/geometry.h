/* SPDX-License-Identifier: MIT */
#ifndef ONEIOS_S25U_GEOMETRY_H
#define ONEIOS_S25U_GEOMETRY_H

#include <stdbool.h>

typedef struct { double x, y, width, height; } s25u_rect;
typedef struct { double left, right, bottom; } s25u_dock_insets;

typedef struct {
    bool supported;
    bool portrait;
    s25u_rect cutout;
    s25u_rect compact_pill;
    double pill_min_top;
    s25u_dock_insets dock;
} s25u_geometry;

/* On an already identified S25 Ultra, compute geometry in logical points.
 * Unknown layouts return supported=false. Landscape has dock insets only. */
s25u_geometry s25u_geometry_for_viewport(double width, double height);

/* Upward correction for surveyed portrait pill positions. */
double s25u_pill_raise(const s25u_geometry *geometry, double pill_top);

/* Move a dock control into the safe area without resizing it. Return false,
 * leaving it unchanged, when it cannot fit or input is invalid. */
bool s25u_clamp_dock(s25u_rect *control, double width, double height, s25u_dock_insets insets);

#endif
