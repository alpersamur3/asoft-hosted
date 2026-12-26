# Galaxy S25 Ultra UI geometry

This module contains the layout-only part of
[emiliauh/OneiOS@f1508a665](https://github.com/emiliauh/OneiOS/commit/f1508a665fcb279fe7c9f3b97e514711423453cd):
camera cutout measurements, compact Dynamic Island alignment, and keyboard control
insets. It is platform-independent C and runs through `tests/host.sh`.

The 480-, 440-, and 360-point portrait tiers model the layouts reported in
the fork; landscape provides keyboard insets without repositioning the island.
Only call this for a device independently identified as Galaxy S25 Ultra.
Unmeasured viewport sizes are intentionally unsupported, including the
393 × 852 point balanced layout. Nothing changes panel mode, refresh rate, or
guest rendering dimensions.

**Status:** Geometry and keyboard bounds have host tests here. The fork's
Boot 11A notes report the corner-mask result on hardware; this module does not
draw a mask. It only calculates where to place the capsule and dock controls.
The latest landscape keyboard changes have not been retested on a phone.
There is no runtime integration or packaged guest add-on in this PR; it does
not change what any phone renders. An authorized UI renderer and hardware
validation are needed before exposing these calculations at runtime.
