// SPDX-License-Identifier: MIT
// The part of android.graphics the screen keyboard draws with, on AWT: for the host test (tests/TestKeyboard.java) only.
package android.graphics;

import java.awt.geom.Path2D;

public class Path {
    final Path2D.Float shape = new Path2D.Float(Path2D.WIND_NON_ZERO);

    public void moveTo(float x, float y) { shape.moveTo(x, y); }

    public void lineTo(float x, float y) { shape.lineTo(x, y); }

    public void quadTo(float cx, float cy, float x, float y) { shape.quadTo(cx, cy, x, y); }

    public void cubicTo(float ax, float ay, float bx, float by, float x, float y) { shape.curveTo(ax, ay, bx, by, x, y); }

    public void close() { shape.closePath(); }
}
