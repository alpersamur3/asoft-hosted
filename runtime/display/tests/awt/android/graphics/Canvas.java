// SPDX-License-Identifier: MIT
// The part of android.graphics the screen keyboard draws with, on AWT: for the host test (tests/TestKeyboard.java) only.
package android.graphics;

import java.awt.AlphaComposite;
import java.awt.BasicStroke;
import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.RenderingHints;
import java.awt.Shape;
import java.awt.geom.AffineTransform;
import java.awt.geom.Ellipse2D;
import java.awt.geom.Line2D;
import java.awt.geom.Rectangle2D;
import java.awt.geom.RoundRectangle2D;
import java.awt.image.BufferedImage;
import java.util.ArrayDeque;

public class Canvas {
    private final Graphics2D g;
    private final int width, height;
    private final ArrayDeque<AffineTransform> saved = new ArrayDeque<>();
    public int shapes;                              // how many were drawn

    public Canvas(BufferedImage image) {
        width = image.getWidth();
        height = image.getHeight();
        g = image.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_ANTIALIASING, RenderingHints.VALUE_ANTIALIAS_ON);
        g.setRenderingHint(RenderingHints.KEY_STROKE_CONTROL, RenderingHints.VALUE_STROKE_PURE);
    }

    public void drawColor(int colour, PorterDuff.Mode mode) {
        AffineTransform keep = g.getTransform();
        g.setTransform(new AffineTransform());
        g.setComposite(mode == PorterDuff.Mode.CLEAR ? AlphaComposite.Clear : AlphaComposite.SrcOver);
        g.setColor(new Color(colour, true));
        g.fillRect(0, 0, width, height);
        g.setComposite(AlphaComposite.SrcOver);
        g.setTransform(keep);
    }

    private void put(Shape shape, Paint p) {
        shapes++;
        g.setColor(new Color(p.colour, true));
        if (p.style == Paint.Style.STROKE) {
            g.setStroke(new BasicStroke(p.width, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND));
            g.draw(shape);
        } else g.fill(shape);
    }

    public void drawRect(float l, float t, float r, float b, Paint p) { put(new Rectangle2D.Float(l, t, r - l, b - t), p); }

    public void drawRoundRect(float l, float t, float r, float b, float rx, float ry, Paint p) {
        put(new RoundRectangle2D.Float(l, t, r - l, b - t, 2 * rx, 2 * ry), p);
    }

    public void drawCircle(float x, float y, float radius, Paint p) { put(new Ellipse2D.Float(x - radius, y - radius, 2 * radius, 2 * radius), p); }

    public void drawPath(Path path, Paint p) { put(path.shape, p); }

    public void drawLine(float x0, float y0, float x1, float y1, Paint p) { put(new Line2D.Float(x0, y0, x1, y1), p); }

    public int save() {
        saved.push(g.getTransform());
        return saved.size();
    }

    public void restore() { g.setTransform(saved.pop()); }

    public void translate(float x, float y) { g.translate(x, y); }

    public void scale(float x, float y) { g.scale(x, y); }
}
