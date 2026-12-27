// SPDX-License-Identifier: MIT
// The part of android.graphics the screen keyboard draws with, on AWT: for the host test (tests/TestKeyboard.java) only.
package android.graphics;

public class Paint {
    public enum Style { FILL, STROKE, FILL_AND_STROKE }
    public enum Cap { BUTT, ROUND, SQUARE }
    public enum Join { MITER, ROUND, BEVEL }

    int colour = 0xff000000;
    Style style = Style.FILL;
    float width = 1;

    public Paint(int flags) { }

    public void setColor(int c) { colour = c; }

    public void setStyle(Style s) { style = s; }

    public void setStrokeWidth(float w) { width = w; }

    public void setStrokeCap(Cap cap) { }

    public void setStrokeJoin(Join join) { }
}
