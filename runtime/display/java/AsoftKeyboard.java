// SPDX-License-Identifier: MIT
// The keyboard on the screen (asoft-osk=1): what xnuhost says on <session>/osk.sock, drawn on layers of its own above the guest's frame.
// The layout, the keys and the touches are xnuhost's (runtime/xnuhost/src/asoft_osk.c): this only draws. The framework is reached by
// reflection, as the rest of the helper; the legends are paths (AsoftGlyphs), so no font is loaded here. tests/TestKeyboard.java runs
// the same drawing on the host's JVM into PNG files (tests/awt: android.graphics on AWT).
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;

final class AsoftKeyboard {
    static final int PLAIN = 0, MOD = 1, CAPS = 2, MISSION = 3, SPOTLIGHT = 4, MODE = 5, HIDE = 6, MOVE = 7;
    private static final int RGBA_8888 = 1, Z = Integer.MAX_VALUE;          // above the frame's layer (OneiOSDisplay's TOP)

    // ---- what xnuhost says --------------------------------------------------------------------
    static final class Key {
        int x, y, w, h, state, kind;
        String label, sub;
    }

    static final class State {
        int frameWidth, frameHeight;
        boolean shown, trackpad;
        char style;
        int[] panel, button;                                // {x, y, w, h}; {x, y, size, pressed}
        final ArrayList<Key> keys = new ArrayList<>();
    }

    /** xh_osk_describe's text (asoft_osk.c); null when it is not that. */
    static State parse(String text) {
        try {
            String[] lines = text.split("\n");
            String[] head = lines[0].split(" ");
            if (head.length < 7 || !head[0].equals("asoft-osk") || !head[1].equals("1")) return null;
            State s = new State();
            s.frameWidth = Integer.parseInt(head[2]);
            s.frameHeight = Integer.parseInt(head[3]);
            s.shown = head[4].equals("1");
            s.trackpad = head[5].equals("1");
            s.style = head[6].charAt(0);
            for (int i = 1; i < lines.length; i++) {
                String[] p = lines[i].split(" ", 8);
                if (p[0].equals("panel")) s.panel = numbers(p, 4);
                else if (p[0].equals("button")) s.button = numbers(p, 4);
                else if (p[0].equals("key") && p.length == 8) {
                    Key k = new Key();
                    k.x = Integer.parseInt(p[1]); k.y = Integer.parseInt(p[2]);
                    k.w = Integer.parseInt(p[3]); k.h = Integer.parseInt(p[4]);
                    k.state = Integer.parseInt(p[5]); k.kind = Integer.parseInt(p[6]);
                    int tab = p[7].indexOf('\t');
                    k.label = tab < 0 ? p[7] : p[7].substring(0, tab);
                    k.sub = tab < 0 ? "" : p[7].substring(tab + 1);
                    s.keys.add(k);
                }
            }
            if (s.frameWidth <= 0 || s.frameHeight <= 0 || (s.shown ? s.panel == null : s.button == null)) return null;
            int[] area = s.shown ? new int[]{s.panel[2], s.panel[3]} : new int[]{s.button[2], s.button[2]};
            return area[0] > 0 && area[1] > 0 && area[0] <= 16384 && area[1] <= 16384 ? s : null;
        } catch (RuntimeException malformed) {
            return null;
        }
    }

    private static int[] numbers(String[] p, int count) {
        int[] v = new int[count];
        for (int i = 0; i < count; i++) v[i] = Integer.parseInt(p[i + 1]);
        return v;
    }

    // ---- colours: asoft-osk-style a silver, b black (the default), c glass -----------------------
    private static final class Colours {
        final int panel, edge, key, shadow, ink, faint, pressed, locked, led, button;
        Colours(int panel, int edge, int key, int shadow, int ink, int faint, int pressed, int locked, int led, int button) {
            this.panel = panel; this.edge = edge; this.key = key; this.shadow = shadow; this.ink = ink;
            this.faint = faint; this.pressed = pressed; this.locked = locked; this.led = led; this.button = button;
        }
    }

    private static Colours colours(char style) {
        if (style == 'a') return new Colours(0xffd0d3d8, 0xffaaadb3, 0xfffcfcfd, 0xff92959c, 0xff262628, 0xff6e6f74, 0xffd6d8dd, 0xffbcbfc6, 0xff34c759, 0xe1fcfcfd);
        if (style == 'c') return new Colours(0xb4181a20, 0x3cffffff, 0x2affffff, 0x3c000000, 0xfaffffff, 0xc8e1e4eb, 0x6effffff, 0x8cffffff, 0xff30d158, 0x961e2026);
        return new Colours(0xff1d1d1f, 0xff3a3a3d, 0xff303033, 0xff080809, 0xfff2f2f5, 0xffa0a0a6, 0xff5c5c61, 0xff78787e, 0xff30d158, 0xe128282b);
    }

    // ---- android.graphics by reflection ----------------------------------------------------------
    private static final class Gfx {
        final Method drawColor, drawRect, drawRound, drawCircle, drawPath, drawLine, save, restore, translate, scale;
        final Method setColor, setStyle, setWidth, moveTo, lineTo, quadTo, cubicTo, close;
        final Class<?> path;
        final Object paint, fill, stroke, clear;
        final Object[] glyphs = new Object[AsoftGlyphs.PATH.length];        // a Path per character, made at first use

        Gfx() throws Exception {
            Class<?> canvas = Class.forName("android.graphics.Canvas"), paintClass = Class.forName("android.graphics.Paint");
            Class<?> style = Class.forName("android.graphics.Paint$Style"), cap = Class.forName("android.graphics.Paint$Cap");
            Class<?> join = Class.forName("android.graphics.Paint$Join"), mode = Class.forName("android.graphics.PorterDuff$Mode");
            path = Class.forName("android.graphics.Path");
            Class<?> f = float.class;
            drawColor = canvas.getMethod("drawColor", int.class, mode);
            drawRect = canvas.getMethod("drawRect", f, f, f, f, paintClass);
            drawRound = canvas.getMethod("drawRoundRect", f, f, f, f, f, f, paintClass);
            drawCircle = canvas.getMethod("drawCircle", f, f, f, paintClass);
            drawPath = canvas.getMethod("drawPath", path, paintClass);
            drawLine = canvas.getMethod("drawLine", f, f, f, f, paintClass);
            save = canvas.getMethod("save");
            restore = canvas.getMethod("restore");
            translate = canvas.getMethod("translate", f, f);
            scale = canvas.getMethod("scale", f, f);
            setColor = paintClass.getMethod("setColor", int.class);
            setStyle = paintClass.getMethod("setStyle", style);
            setWidth = paintClass.getMethod("setStrokeWidth", f);
            moveTo = path.getMethod("moveTo", f, f);
            lineTo = path.getMethod("lineTo", f, f);
            quadTo = path.getMethod("quadTo", f, f, f, f);
            cubicTo = path.getMethod("cubicTo", f, f, f, f, f, f);
            close = path.getMethod("close");
            paint = paintClass.getConstructor(int.class).newInstance(1);      // ANTI_ALIAS_FLAG
            paintClass.getMethod("setStrokeCap", cap).invoke(paint, cap.getField("ROUND").get(null));
            paintClass.getMethod("setStrokeJoin", join).invoke(paint, join.getField("ROUND").get(null));
            fill = style.getField("FILL").get(null);
            stroke = style.getField("STROKE").get(null);
            clear = mode.getField("CLEAR").get(null);
        }

        private Object filled(int colour) throws Exception {
            setColor.invoke(paint, colour);
            setStyle.invoke(paint, fill);
            return paint;
        }

        private Object stroked(int colour, float width) throws Exception {
            setColor.invoke(paint, colour);
            setStyle.invoke(paint, stroke);
            setWidth.invoke(paint, width);
            return paint;
        }

        void round(Object c, float l, float t, float r, float b, float radius, int colour) throws Exception {
            drawRound.invoke(c, l, t, r, b, radius, radius, filled(colour));
        }

        void frame(Object c, float l, float t, float r, float b, float radius, int colour, float width) throws Exception {
            drawRound.invoke(c, l, t, r, b, radius, radius, stroked(colour, width));
        }

        void disc(Object c, float x, float y, float radius, int colour) throws Exception { drawCircle.invoke(c, x, y, radius, filled(colour)); }

        void ring(Object c, float x, float y, float radius, int colour, float width) throws Exception {
            drawCircle.invoke(c, x, y, radius, stroked(colour, width));
        }

        void line(Object c, int colour, float width, float... xy) throws Exception {
            Object p = path.getConstructor().newInstance();
            moveTo.invoke(p, xy[0], xy[1]);
            for (int i = 2; i + 1 < xy.length; i += 2) lineTo.invoke(p, xy[i], xy[i + 1]);
            drawPath.invoke(c, p, stroked(colour, width));
        }

        private Object glyph(int index) throws Exception {
            if (glyphs[index] != null) return glyphs[index];
            Object p = path.getConstructor().newInstance();
            String d = AsoftGlyphs.PATH[index];
            float[] v = new float[6];
            int i = 0;
            while (i < d.length()) {
                char op = d.charAt(i++);
                int want = op == 'M' || op == 'L' ? 2 : op == 'Q' ? 4 : op == 'C' ? 6 : 0;
                for (int k = 0; k < want; k++) {
                    while (d.charAt(i) == ' ') i++;
                    int start = i++;
                    while (i < d.length() && d.charAt(i) >= '0' && d.charAt(i) <= '9') i++;
                    v[k] = Integer.parseInt(d.substring(start, i));
                }
                if (op == 'M') moveTo.invoke(p, v[0], v[1]);
                else if (op == 'L') lineTo.invoke(p, v[0], v[1]);
                else if (op == 'Q') quadTo.invoke(p, v[0], v[1], v[2], v[3]);
                else if (op == 'C') cubicTo.invoke(p, v[0], v[1], v[2], v[3], v[4], v[5]);
                else if (op == 'Z') close.invoke(p);
            }
            return glyphs[index] = p;
        }

        static float width(String s, float em) {
            int units = 0;
            for (int i = 0; i < s.length(); i++) {
                int g = AsoftGlyphs.CHARS.indexOf(s.charAt(i));
                if (g >= 0) units += AsoftGlyphs.ADVANCE[g];
            }
            return units * em / AsoftGlyphs.UNITS;
        }

        /** s with its baseline at y; align -1: it starts at x, 0: centred on x, 1: it ends at x. */
        void text(Object c, String s, float x, float y, float em, int align, int colour) throws Exception {
            float at = align < 0 ? x : align > 0 ? x - width(s, em) : x - width(s, em) / 2, k = em / AsoftGlyphs.UNITS;
            Object p = filled(colour);
            for (int i = 0; i < s.length(); i++) {
                int g = AsoftGlyphs.CHARS.indexOf(s.charAt(i));
                if (g < 0) continue;
                save.invoke(c);
                translate.invoke(c, at, y);
                scale.invoke(c, k, k);
                drawPath.invoke(c, glyph(g), p);
                restore.invoke(c);
                at += AsoftGlyphs.ADVANCE[g] * k;
            }
        }

        /** s centred on x, its capitals centred on y. */
        void middle(Object c, String s, float x, float y, float em, int colour) throws Exception {
            text(c, s, x, y + em * AsoftGlyphs.CAP / AsoftGlyphs.UNITS / 2, em, 0, colour);
        }
    }

    private static Gfx gfx;

    private static synchronized Gfx gfx() throws Exception {
        if (gfx == null) gfx = new Gfx();
        return gfx;
    }

    // ---- the drawing -------------------------------------------------------------------------
    /** The legends that are pictures; u = a unit of about the key's height / 80. */
    private static void icon(Gfx g, Object c, int kind, float x, float y, float u, int ink) throws Exception {
        float w = 4.2f * u;
        if (kind == SPOTLIGHT) {
            g.ring(c, x - 4 * u, y - 4 * u, 14 * u, ink, w);
            g.line(c, ink, w, x + 6 * u, y + 6 * u, x + 19 * u, y + 19 * u);
        } else if (kind == MISSION) {
            g.frame(c, x - 30 * u, y - 19 * u, x - 5 * u, y + 2 * u, 4 * u, ink, w * .8f);
            g.frame(c, x + 3 * u, y - 19 * u, x + 30 * u, y + 2 * u, 4 * u, ink, w * .8f);
            g.frame(c, x - 15 * u, y + 8 * u, x + 15 * u, y + 23 * u, 4 * u, ink, w * .8f);
        } else if (kind == MODE) {                                 // a trackpad: the pad and its click edge
            g.frame(c, x - 30 * u, y - 22 * u, x + 30 * u, y + 22 * u, 7 * u, ink, w);
            g.line(c, ink, w * .7f, x - 30 * u, y + 9 * u, x + 30 * u, y + 9 * u);
        } else if (kind == HIDE) {                                 // a keyboard with a chevron under it
            g.frame(c, x - 33 * u, y - 27 * u, x + 33 * u, y + 9 * u, 6 * u, ink, w * .85f);
            for (int i = 0; i < 5; i++) {
                g.round(c, x + (-25 + 11.4f * i) * u, y - 19 * u, x + (-19 + 11.4f * i) * u, y - 13 * u, 1.5f * u, ink);
                if (i < 4) g.round(c, x + (-19 + 11.4f * i) * u, y - 9 * u, x + (-13 + 11.4f * i) * u, y - 3 * u, 1.5f * u, ink);
            }
            g.round(c, x - 16 * u, y, x + 16 * u, y + 4 * u, 2 * u, ink);
            g.line(c, ink, w, x - 12 * u, y + 18 * u, x, y + 28 * u, x + 12 * u, y + 18 * u);
        } else if (kind == MOVE) {                                 // up and down
            g.line(c, ink, w, x - 15 * u, y - 7 * u, x, y - 22 * u, x + 15 * u, y - 7 * u);
            g.line(c, ink, w, x - 15 * u, y + 7 * u, x, y + 22 * u, x + 15 * u, y + 7 * u);
        }
    }

    private static void key(Gfx g, Object c, Key k, Colours p, int frameWidth) throws Exception {
        float x = k.x, y = k.y, w = k.w, h = k.h, radius = Math.min(16, h * 0.2f), drop = k.state == 1 ? 0 : 4;
        g.round(c, x, y + 4, x + w, y + h, radius, p.shadow);
        float top = y + 4 - drop, bottom = y + h - drop, cx = x + w / 2, cy = (top + bottom) / 2;
        g.round(c, x, top, x + w, bottom, radius, k.state == 1 ? p.pressed : k.state == 3 && k.kind == MOD ? p.locked : p.key);
        float small = Math.max(18, Math.min(h, 130) * 0.22f);
        if (k.kind == MISSION || k.kind == SPOTLIGHT || k.kind == MODE || k.kind == HIDE || k.kind == MOVE) {
            icon(g, c, k.kind, cx, cy, h / 80, p.ink);
            if (k.kind == MODE && k.state == 3) g.disc(c, x + 23, top + 19, 7, p.led);
            return;
        }
        if (k.kind == CAPS || k.kind == MOD) {
            boolean on = k.state == 2 || k.state == 3;
            if (k.kind == CAPS || on) {
                if (k.state == 3) g.disc(c, x + 26, top + 24, 8, p.led);
                else g.ring(c, x + 26, top + 24, 7, on ? p.led : p.faint, on ? 4 : 2);
            }
            boolean right = k.kind == MOD && cx > frameWidth / 2f;
            if (right) g.text(c, k.label, x + w - 18, bottom - 18, small, 1, p.ink);
            else g.text(c, k.label, x + 18, bottom - 18, small, -1, p.ink);
            if (!k.sub.isEmpty()) {
                float em = h * 0.27f, middle = top + 30 + em * AsoftGlyphs.CAP / AsoftGlyphs.UNITS / 2;
                if (right) g.text(c, k.sub, x + 22, middle, em, -1, p.ink);
                else g.text(c, k.sub, x + w - 20, middle, em, 1, p.ink);
            }
            return;
        }
        String s = k.label;
        if (s.equals("esc") || s.equals("tab")) g.text(c, s, x + 18, bottom - 16, small, -1, p.ink);
        else if (s.equals("delete") || s.equals("return")) g.text(c, s, x + w - 18, bottom - 18, small, 1, p.ink);
        else if (s.length() == 1 && "◀▲▼▶".indexOf(s.charAt(0)) >= 0) g.middle(c, s, cx, cy, h * 0.32f, p.ink);
        else if (s.length() > 1 && s.charAt(0) == 'F') g.middle(c, s, cx, cy, h * 0.30f, p.ink);
        else if (s.length() == 1 && Character.isLetter(s.charAt(0))) g.middle(c, s, cx, cy, h * 0.36f, p.ink);
        else if (!s.isEmpty() && !k.sub.isEmpty()) {
            g.middle(c, k.sub, cx, top + h * 0.28f, h * 0.25f, p.faint);
            g.middle(c, s, cx, top + h * 0.68f, h * 0.30f, p.ink);
        } else if (!s.isEmpty()) g.middle(c, s, cx, cy, h * 0.34f, p.ink);
    }

    /**
     * The state on a canvas whose pixels are the shown area's (the panel, or the button) times sx, sy: the canvas is scaled and moved
     * to the guest frame's coordinates, cleared and drawn.
     */
    static void draw(Object canvas, State s, float sx, float sy) throws Exception {
        Gfx g = gfx();
        Colours p = colours(s.style);
        int[] area = s.shown ? s.panel : new int[]{s.button[0], s.button[1], s.button[2], s.button[2]};
        g.drawColor.invoke(canvas, 0, g.clear);
        g.save.invoke(canvas);
        g.scale.invoke(canvas, sx, sy);
        g.translate.invoke(canvas, (float) -area[0], (float) -area[1]);
        if (s.shown) {
            float l = area[0], t = area[1], r = area[0] + area[2], b = area[1] + area[3];
            g.drawRect.invoke(canvas, l, t, r, b, g.filled(p.panel));
            boolean top = t == 0;                                  // the edge towards the picture
            g.drawRect.invoke(canvas, l, top ? b - 2 : t, r, top ? b : t + 2, g.filled(p.edge));
            for (Key k : s.keys) key(g, canvas, k, p, s.frameWidth);
        } else {
            float x = area[0], y = area[1], size = area[2], cx = x + size / 2, cy = y + size / 2, u = size / 100;
            g.disc(canvas, cx, cy, size / 2 - 2, p.button);
            g.ring(canvas, cx, cy, size / 2 - 2, p.edge, 3);
            if (s.button[3] != 0) g.disc(canvas, cx, cy, size / 2 - 4, p.pressed);
            g.frame(canvas, cx - 30 * u, cy - 18 * u, cx + 30 * u, cy + 18 * u, 7 * u, p.ink, 3.6f * u);
            for (int row = 0; row < 2; row++)
                for (int i = 0; i < 5 - row; i++) {
                    float gx = cx + (-22 + 10 * i + 5 * row) * u;
                    g.round(canvas, gx, cy + (-10 + 9 * row) * u, gx + 5 * u, cy + (-5 + 9 * row) * u, 1.4f * u, p.ink);
                }
            g.round(canvas, cx - 14 * u, cy + 8 * u, cx + 14 * u, cy + 12 * u, 2 * u, p.ink);
        }
        g.restore.invoke(canvas);
    }

    // ---- the layers and the socket -------------------------------------------------------------
    private static final class Plane {                             // a layer with its own buffer queue, made at first show
        Object layer, queue, surface;
        int width, height;
    }

    private final String socket;
    private final int[] fit, guest;                                // the frame's place on the panel, and its size
    private final Plane keyboard = new Plane(), button = new Plane();
    private long handle;
    private Thread thread;

    private AsoftKeyboard(String socket, int[] fit, int[] guest) {
        this.socket = socket;
        this.fit = fit.clone();
        this.guest = guest.clone();
    }

    /** Draws what xnuhost says on the socket until it closes or stop(). */
    static AsoftKeyboard start(String socket, int[] fit, int[] guest) {
        AsoftKeyboard k = new AsoftKeyboard(socket, fit, guest);
        k.thread = new Thread(k::run, "screen keyboard");
        k.thread.setDaemon(true);
        k.thread.start();
        return k;
    }

    void stop() {
        synchronized (this) { if (handle != 0) OneiOSDisplay.nShutdown(handle); }
        try { thread.join(2000); } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
    }

    private void run() {
        long opened = OneiOSDisplay.nOpen(socket, 3000);
        if (opened == 0) { OneiOSDisplay.log("screen keyboard: nothing at " + socket); return; }
        synchronized (this) { handle = opened; }
        Object tx = null;
        try {
            tx = OneiOSDisplay.TX.getConstructor().newInstance();
            byte[] message = new byte[65536];
            OneiOSDisplay.log("screen keyboard: connected");
            for (;;) {
                int n = OneiOSDisplay.nText(opened, message);
                if (n <= 0) break;
                State s = parse(new String(message, 0, n, StandardCharsets.UTF_8));
                if (s != null) show(tx, s);
            }
        } catch (Throwable failed) {
            OneiOSDisplay.log("screen keyboard: not shown (" + failed + ")");
        } finally {
            if (tx != null) {
                for (Plane p : new Plane[]{keyboard, button}) drop(tx, p);
                OneiOSDisplay.tx(tx, "apply", new Class<?>[]{});
            }
            synchronized (this) { handle = 0; }
            OneiOSDisplay.nClose(opened);
        }
    }

    private void show(Object tx, State s) throws Exception {
        float sx = fit[2] / (float) guest[0], sy = fit[3] / (float) guest[1];
        int[] area = s.shown ? s.panel : new int[]{s.button[0], s.button[1], s.button[2], s.button[2]};
        Plane plane = s.shown ? keyboard : button, other = s.shown ? button : keyboard;
        int width = Math.max(1, Math.round(area[2] * sx)), height = Math.max(1, Math.round(area[3] * sy));
        if (plane.layer != null && (plane.width != width || plane.height != height)) drop(tx, plane);
        if (plane.layer == null) {
            String name = s.shown ? "asoft screen keyboard" : "asoft keyboard button";
            plane.layer = OneiOSDisplay.layer(name);
            plane.queue = OneiOSDisplay.queue(name, plane.layer, width, height, RGBA_8888);
            plane.surface = plane.queue.getClass().getMethod("createSurface").invoke(plane.queue);
            plane.width = width;
            plane.height = height;
        }
        Class<?> control = OneiOSDisplay.SC, f = float.class;
        OneiOSDisplay.tx(tx, "setPosition", new Class<?>[]{control, f, f}, plane.layer, fit[0] + area[0] * sx, fit[1] + area[1] * sy);
        OneiOSDisplay.place(tx, plane.layer, Z);
        if (other.layer != null) OneiOSDisplay.tx(tx, "hide", new Class<?>[]{control}, other.layer);
        OneiOSDisplay.tx(tx, "apply", new Class<?>[]{});
        Object canvas = plane.surface.getClass().getMethod("lockCanvas", Class.forName("android.graphics.Rect")).invoke(plane.surface, (Object) null);
        try {
            draw(canvas, s, sx, sy);
        } finally {
            plane.surface.getClass().getMethod("unlockCanvasAndPost", Class.forName("android.graphics.Canvas")).invoke(plane.surface, canvas);
        }
    }

    private static void drop(Object tx, Plane p) {
        if (p.layer == null) return;
        if (!OneiOSDisplay.tx(tx, "remove", new Class<?>[]{OneiOSDisplay.SC}, p.layer)) OneiOSDisplay.tx(tx, "hide", new Class<?>[]{OneiOSDisplay.SC}, p.layer);
        OneiOSDisplay.tx(tx, "apply", new Class<?>[]{});
        if (p.surface != null) OneiOSDisplay.quiet(p.surface, "release");
        if (p.queue != null) OneiOSDisplay.quiet(p.queue, "destroy");
        p.layer = p.queue = p.surface = null;
    }
}
