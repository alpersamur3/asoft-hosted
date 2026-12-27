// SPDX-License-Identifier: MIT
// The display helper's Java half: a root, framework-independent SurfaceControl layer on the built-in
// display (the pattern of the OneOS fork's OneOSBootStatus, which draws while system_server is down).
// Run by app_process through bin/oneios-display; only surfaceflinger has to be running.
// Every android.* class is reached by reflection, so this compiles with a JDK alone and a method a
// release renamed is a fallback here, not a build error. The socket, the mapped frame and the copy
// into the layer's buffers are native (src/jni.c).

import java.lang.reflect.Method;
import java.util.concurrent.Callable;

public final class OneiOSDisplay {
    static native long nOpen(String socket, int waitMs);
    // The panel's mode and, when a monitor is on the USB-C port, its mode (monitor width 0: none); then xnuhost's hello. With a panel
    // width of 0 only the hello is taken (display2.sock: the second display's frame).
    private static native boolean nHello(long handle, int width, int height, int hz, int monitorWidth, int monitorHeight, int monitorHz);
    // On display2.sock: a monitor was plugged in (its mode) or pulled (width 0). xnuhost tells the guest, which adds the display or removes it.
    private static native boolean nMonitor(long handle, int width, int height, int hz);
    private static native int[] nInfo(long handle);                    // width, height, stride, format
    private static native int[] nFit(int sw, int sh, int dw, int dh);  // x, y, w, h
    private static native int nRotation(long handle);                  // xnuhost's turn after the hello (Surface.ROTATION_*), 0 none
    private static native int nRun(long handle, Object surface, int format);
    private static native int nRunRing(long handle, Object layer);     // RING_UNSUPPORTED: not here; nRun copies instead
    private static final int RING_UNSUPPORTED = -100;
    static native void nClose(long handle);
    // The screen keyboard's socket (osk.sock, opened with nOpen): one message into `into` and its length; 0 or less: closed or stopped.
    static native int nText(long handle, byte[] into);
    static native void nShutdown(long handle);                       // ends a waiting nText

    private static final int RGBX_8888 = 2, BGRA_8888 = 5;
    private static final int TOP = Integer.MAX_VALUE - 1;
    static Class<?> SC, TX;

    static void log(String line) { System.err.println("oneios-display: " + line); }

    /** run()'s answer when xnuhost closed the socket without asking this helper to stop. */
    static final int CLOSED = 6;
    /** As many reconnections as xnuhost restarts the guest in place (XNUHOST_RESTARTS in runtime/xnuhost/src/main.c, guest_restart). */
    static final int RECONNECTS = 8;

    /**
     * Runs once, and again while xnuhost closed the socket without a stop, up to RECONNECTS times; the exit code.
     * A guest restart in place (iOS restarting itself, or its kernel starting the Data store over for a new seed:
     * the first boot of every new image) re-execs xnuhost, which closes this socket and makes it again.
     * The helper connects again instead of leaving: before 2026-12-06 it left, xnuhost found "no helper connected
     * within 10 s", and iOS ran on with nothing showing it (upstream OneiOS c5bdeea2). The return to One UI kills
     * this process (oneios_return.sh); without that, nOpen's wait (--wait) ends it with 3.
     */
    static int runAgain(Callable<Integer> once) throws Exception {
        int code = once.call();
        for (int again = 1; code == CLOSED && again <= RECONNECTS; again++) {
            log("xnuhost closed the socket without a stop: connecting again (" + again + " of " + RECONNECTS + "; a guest restart in place)");
            code = once.call();
        }
        return code == CLOSED ? 0 : code;
    }

    public static void main(String[] args) {
        int code;
        try { code = runAgain(() -> run(args)); } catch (Throwable failure) { failure.printStackTrace(System.err); code = 5; }
        System.err.flush();
        System.exit(code);
    }

    private static int usage() {
        log("usage: oneios-display (--session DIR | --socket PATH) [--takeover] [--wait SECONDS] [--logical WxH] [--panel inner|cover]"
            + " [--hz N] [--format bgra|rgbx] [--no-projection] [--copy]");
        return 2;
    }

    private static int run(String[] args) throws Exception {
        String socket = null, lib = null;
        int wait = 30, hz = 0, format = RGBX_8888;            // not B,G,R,A: Android 16's GLES surfaceflinger aborts on it (xhd.h)
        boolean takeover = false, projection = true, own = true;
        int[] logical = null;
        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if (a.equals("--takeover")) { takeover = true; continue; }
            if (a.equals("--no-projection")) { projection = false; continue; }
            if (a.equals("--copy")) { own = false; continue; }
            if (i + 1 >= args.length) return usage();
            String v = args[++i];
            if (a.equals("--session")) socket = v + "/display.sock";
            else if (a.equals("--socket")) socket = v;
            else if (a.equals("--lib")) lib = v;
            else if (a.equals("--wait")) wait = Integer.parseInt(v);
            else if (a.equals("--hz")) hz = Integer.parseInt(v);
            else if (a.equals("--logical")) { String[] p = v.split("x"); logical = new int[]{Integer.parseInt(p[0]), Integer.parseInt(p[1])}; }
            else if (a.equals("--panel")) { if (!v.equals("inner") && !v.equals("cover")) return usage(); wantPanel = v; }
            else if (a.equals("--format")) format = v.equals("rgbx") ? RGBX_8888 : BGRA_8888;
            else return usage();
        }
        if (socket == null || lib == null) return usage();
        System.load(lib);
        SC = Class.forName("android.view.SurfaceControl");
        TX = Class.forName("android.view.SurfaceControl$Transaction");

        // The socket first: without xnuhost there is nothing to show and no layer is made.
        long handle = nOpen(socket, wait * 1000);
        if (handle == 0) return 3;

        // Then the panel, then the frame: in a session xnuhost sizes the guest's frame from this report.
        Object transaction = TX.getConstructor().newInstance();
        int[] panel = panel(transaction, takeover && projection, takeover, logical);
        // A monitor on the USB-C port is reported with the panel: xnuhost then gives the guest a second display for it
        // (virtio-gpu scanout 1) and serves its frame on display2.sock, instead of the monitor mirroring the panel's frame.
        int[] monitor = takeover && displayCalls != null ? monitor() : null;
        log("reporting the panel to xnuhost: " + panel[0] + "x" + panel[1] + " at " + panel[2] + " Hz");
        if (!nHello(handle, panel[0], panel[1], panel[2], monitor == null ? 0 : monitor[0], monitor == null ? 0 : monitor[1], monitor == null ? 0 : monitor[2])) {
            nClose(handle);
            return 3;
        }
        int[] guest = nInfo(handle);
        log("guest frame " + guest[0] + "x" + guest[1] + ", stride " + guest[2]);
        // xnuhost's rotate=: the frame lies turned on the panel (the phone held sideways). The display's projection is
        // turned by as much, so the layer space is the turned panel and the frame covers it 1:1; surfaceflinger turns
        // the picture onto the glass. Without a projection of ours (not a takeover) the frame stays letterboxed.
        int rotation = nRotation(handle);
        if (rotation != 0) {
            if (turn(transaction, rotation)) {
                if (rotation % 2 == 1) panel = new int[]{panel[1], panel[0], panel[2]};
                log("display turned by " + rotation * 90 + " degrees as xnuhost asks: the layer space is " + panel[0] + "x" + panel[1]);
            } else {
                log("xnuhost asks for a turn by " + rotation * 90 + " degrees, but the display's projection is not ours: the frame is letterboxed");
            }
        }
        if (hz <= 0) hz = panel[2];
        int[] fit = nFit(guest[0], guest[1], panel[0], panel[1]);
        log("panel " + panel[0] + "x" + panel[1] + " at " + hz + " Hz; the frame at " + fit[0] + "," + fit[1] + " " + fit[2] + "x" + fit[3]);

        Object back = null, backQueue = null, backSurface = null, layer = null, queue = null, surface = null;
        AsoftKeyboard keyboard = null;
        int result;
        try {
            // Black behind the frame where its aspect leaves bars (and under its first buffer).
            if (fit[2] != panel[0] || fit[3] != panel[1]) {
                back = layer("OneiOS display background");
                backQueue = queue("OneiOS display background", back, panel[0], panel[1], RGBX_8888);
                backSurface = backQueue.getClass().getMethod("createSurface").invoke(backQueue);
                place(transaction, back, TOP - 1);
                tx(transaction, "apply", new Class<?>[]{});
                Class<?> rect = Class.forName("android.graphics.Rect");
                Object canvas = backSurface.getClass().getMethod("lockCanvas", rect).invoke(backSurface, (Object) null);
                canvas.getClass().getMethod("drawColor", int.class).invoke(canvas, 0xff000000);
                backSurface.getClass().getMethod("unlockCanvasAndPost", Class.forName("android.graphics.Canvas")).invoke(backSurface, canvas);
            }
            // The frame's layer: buffers of the guest's size. The guest renders the panel's native mode,
            // so in a session the layer covers the panel pixel for pixel, with no matrix and no bars;
            // a frame of another size (a mismatch) is scaled to the fit by the compositor (one sampling
            // on the GPU or in an overlay; this process only copies rows).
            layer = layer("OneiOS display");
            boolean exact = fit[2] == guest[0] && fit[3] == guest[1];
            float sx = fit[2] / (float) guest[0], sy = fit[3] / (float) guest[1];
            Class<?>[] f4 = {SC, float.class, float.class, float.class, float.class};
            if (exact) log("the frame is the panel's size: shown 1:1, not scaled");
            else if (!tx(transaction, "setMatrix", f4, layer, sx, 0f, 0f, sy)
                && !tx(transaction, "setScale", new Class<?>[]{SC, float.class, float.class}, layer, sx, sy))
                log("the layer could not be scaled: the frame shows at its own size");
            if (!tx(transaction, "setPosition", new Class<?>[]{SC, float.class, float.class}, layer, (float) fit[0], (float) fit[1]))
                log("the layer could not be placed");
            tx(transaction, "setOpaque", new Class<?>[]{SC, boolean.class}, layer, true);   // the guest's X byte is not alpha
            if (!tx(transaction, "setFrameRate", new Class<?>[]{SC, float.class, int.class}, layer, (float) hz, 0))
                log("no frame rate vote: surfaceflinger keeps its own refresh rate");
            place(transaction, layer, TOP);
            tx(transaction, "apply", new Class<?>[]{});
            log("layer up");
            // The keyboard on the screen (xnuhost's asoft-osk=1): it makes osk.sock next to display.sock before the hello.
            String osk = new java.io.File(new java.io.File(socket).getParentFile(), "osk.sock").getPath();
            if (takeover && new java.io.File(osk).exists()) keyboard = AsoftKeyboard.start(osk, fit, guest);
            else if (takeover) log("screen keyboard: no " + osk + " (asoft-osk is off)");
            // The second display, when xnuhost serves one (display2=auto: always, with a monitor at the start or none): its frame on
            // whatever monitor is plugged in, at any time. Else (an older xnuhost, display2=off) a monitor mirrors the panel's frame.
            if (!(takeover && displayCalls != null && startMonitor(socket, monitor))) {
                if (monitor != null) log("monitor: xnuhost serves no second display: the monitor mirrors the panel's frame");
                if (takeover && displayCalls != null) watchExternal(layer, guest[0], guest[1]);
            }
            // Its own buffers first: xnuhost writes each frame straight into one and the layer shows it (one copy of a frame
            // instead of two). Without them (an older Android or xnuhost, or --copy) a buffer queue on the layer, filled from
            // the memfd's frame.
            result = own ? nRunRing(handle, layer) : RING_UNSUPPORTED;
            if (result == RING_UNSUPPORTED) {
                queue = queue("OneiOS display", layer, guest[0], guest[1], format);
                surface = queue.getClass().getMethod("createSurface").invoke(queue);
                result = nRun(handle, surface, format);
            }
        } finally {
            if (keyboard != null) keyboard.stop();
            dropExternal(transaction);
            for (Object gone : new Object[]{layer, back}) {
                if (gone == null) continue;
                if (!tx(transaction, "remove", new Class<?>[]{SC}, gone)) tx(transaction, "hide", new Class<?>[]{SC}, gone);
            }
            tx(transaction, "apply", new Class<?>[]{});
            for (Object s : new Object[]{surface, backSurface}) if (s != null) quiet(s, "release");
            for (Object q : new Object[]{queue, backQueue}) if (q != null) quiet(q, "destroy");
            nClose(handle);
        }
        log("layer removed");
        // nRunRing / nRun: 0 xnuhost closed the socket, 1 asked to stop by a signal, 2 xnuhost said a newer helper took over
        // (XHDX: this one leaves, a reconnection would only put it in front of the newer one), < 0 a failure.
        return result < 0 ? 4 : result == 0 ? CLOSED : 0;
    }

    // ---- layers -------------------------------------------------------------------------------

    static Object layer(String name) throws Exception {
        Object builder = Class.forName("android.view.SurfaceControl$Builder").getConstructor().newInstance();
        builder.getClass().getMethod("setName", String.class).invoke(builder, name);
        builder.getClass().getMethod("setBLASTLayer").invoke(builder);
        return builder.getClass().getMethod("build").invoke(builder);
    }

    static Object queue(String name, Object layer, int width, int height, int format) throws Exception {
        Class<?> blast = Class.forName("android.graphics.BLASTBufferQueue");
        try {
            return blast.getConstructor(String.class, SC, int.class, int.class, int.class).newInstance(name, layer, width, height, format);
        } catch (NoSuchMethodException changed) {
            Object queue = blast.getConstructor(String.class, boolean.class).newInstance(name, false);
            blast.getMethod("update", SC, int.class, int.class, int.class).invoke(queue, layer, width, height, format);
            return queue;
        }
    }

    /** Top of the built-in display's stack, and visible. */
    static void place(Object transaction, Object layer, int z) throws Exception {
        if (!tx(transaction, "setLayer", new Class<?>[]{SC, int.class}, layer, z)) throw new IllegalStateException("setLayer is gone");
        if (!tx(transaction, "setLayerStack", new Class<?>[]{SC, int.class}, layer, 0)) log("no setLayerStack: the layer stays on the default stack");
        if (!tx(transaction, "show", new Class<?>[]{SC}, layer)
            && !tx(transaction, "setVisibility", new Class<?>[]{SC, boolean.class}, layer, true))
            throw new IllegalStateException("the layer cannot be shown");
    }

    static boolean tx(Object transaction, String name, Class<?>[] types, Object... args) {
        try { TX.getMethod(name, types).invoke(transaction, args); return true; }
        catch (Throwable missing) { return false; }
    }

    static void quiet(Object target, String method) {
        try { target.getClass().getMethod(method).invoke(target); } catch (Throwable ignored) { }
    }

    // ---- the panel ----------------------------------------------------------------------------

    /**
     * Width and height of the space layers are placed in, and the refresh rate to ask for.
     * In a takeover session (system_server gone, surfaceflinger restarted at the return) the panel is put in
     * its native mode, the largest it has, at that mode's highest refresh rate (One UI's resolution setting may
     * have left it at 1080x2340), and the display's projection is set to the mode, unrotated: the layer space
     * is then the panel's own pixels. Otherwise nothing of the display is changed: the logical size comes
     * from the display manager (One UI running), --logical, or the active mode.
     */
    /** The display whose projection panel() set, and the mode it was set to; null when none was set. */
    private static Object projected;
    private static int[] projectedSize;

    /**
     * Turns the projection panel() set by Surface.ROTATION_* {@code rotation}: the layer space becomes the panel turned
     * (1440x3120 by 1 or 3 gives 3120x1440), and surfaceflinger draws it turned onto the panel. Both rectangles are in
     * the turned space (SurfaceControl.setDisplayProjection: the layer stack's rectangle and the oriented display's).
     * ROTATION_90 is Android's own landscape: the phone turned a quarter counter-clockwise, its top to the left.
     */
    private static boolean turn(Object transaction, int rotation) {
        if (projected == null || rotation < 1 || rotation > 3) return false;
        int w = rotation % 2 == 1 ? projectedSize[1] : projectedSize[0], h = rotation % 2 == 1 ? projectedSize[0] : projectedSize[1];
        try {
            Class<?> rect = Class.forName("android.graphics.Rect");
            Object full = rect.getConstructor(int.class, int.class, int.class, int.class).newInstance(0, 0, w, h);
            TX.getMethod("setDisplayProjection", Class.forName("android.os.IBinder"), int.class, rect, rect)
                .invoke(transaction, projected, rotation, full, full);
            TX.getMethod("apply").invoke(transaction);
            return true;
        } catch (Throwable refused) {
            log("the display projection could not be turned (" + refused + ")");
            return false;
        }
    }

    private static int[] panel(Object transaction, boolean project, boolean takeover, int[] logical) {
        Object token = null;
        int[] mode = null;                 // active width, height, hz; native width, height, hz, mode id
        try {
            Object[] display = display();
            token = display[1];
            mode = mode((Long) display[0], token);
            log("panel modes: active " + mode[0] + "x" + mode[1] + " (up to " + mode[2] + " Hz), native " + mode[3] + "x" + mode[4]
                + " at " + mode[5] + " Hz");
            // In a takeover the specs are asked for even when the panel is in its native mode already: One UI's last
            // specs stay in surfaceflinger after system_server stops, and they may hold the refresh far below the
            // panel's (10-30 Hz, set on a hot or dimmed lock screen: the S25 Ultra, 2026-11-17 18:15, a whole session at
            // 30 Hz). The layer's own vote (setFrameRate below) cannot leave the specs' primary range: surfaceflinger
            // lets only a focused layer do that, and nothing has input focus in a session.
            boolean resize = mode[0] != mode[3] || mode[1] != mode[4];
            if (takeover) {
                if (nativeMode(token, mode[6], mode[5]) && resize) {
                    // the switch happens at a vsync of surfaceflinger's: wait for it to be the active mode
                    for (int tries = 0; tries < 20; tries++) {
                        Thread.sleep(50);
                        mode = mode((Long) display[0], token);
                        if (mode[0] == mode[3] && mode[1] == mode[4]) break;
                    }
                }
                if (mode[0] == mode[3] && mode[1] == mode[4]) log("the panel is in its native mode " + mode[0] + "x" + mode[1]);
                else log("the panel stays at " + mode[0] + "x" + mode[1] + ": the guest's frame is scaled to it");
            }
        } catch (Throwable unavailable) {
            log("the display's modes are not readable (" + unavailable + ")");
        }
        int hz = mode != null && mode[2] > 0 ? mode[2] : 120;
        if (project && token != null && mode != null) {
            try {
                Class<?> rect = Class.forName("android.graphics.Rect");
                Object full = rect.getConstructor(int.class, int.class, int.class, int.class).newInstance(0, 0, mode[0], mode[1]);
                TX.getMethod("setDisplayProjection", Class.forName("android.os.IBinder"), int.class, rect, rect)
                    .invoke(transaction, token, 0, full, full);
                TX.getMethod("apply").invoke(transaction);
                log("display projection set to the active mode " + mode[0] + "x" + mode[1]);
                projected = token;
                projectedSize = new int[]{mode[0], mode[1]};
                return new int[]{mode[0], mode[1], hz};
            } catch (Throwable refused) {
                log("the display projection could not be set (" + refused + ")");
            }
        }
        if (!takeover) {
            try {
                Class<?> dm = Class.forName("android.hardware.display.DisplayManagerGlobal");
                Object instance = dm.getMethod("getInstance").invoke(null);
                Object info = dm.getMethod("getDisplayInfo", int.class).invoke(instance, 0);
                return new int[]{info.getClass().getField("logicalWidth").getInt(info), info.getClass().getField("logicalHeight").getInt(info), hz};
            } catch (Throwable noFramework) { /* system_server is not there: the next source */ }
        }
        if (logical != null) return new int[]{logical[0], logical[1], hz};
        if (mode != null) return new int[]{mode[0], mode[1], hz};
        log("panel size unknown: assuming 1440x3120");
        return new int[]{1440, 3120, hz};
    }

    /**
     * Asks surfaceflinger for the panel's native mode: the display's desired mode specs as they are, with the
     * default mode replaced and the refresh ranges opened up to that mode's rate (the object's shape changed
     * between Android releases, so it is read and written back rather than built). system_server, which
     * otherwise owns these specs, is gone in a session; the return restarts surfaceflinger, which starts from
     * its own boot mode again and gets One UI's specs when the framework is back.
     */
    private static boolean nativeMode(Object token, int id, int hz) {
        try {
            Class<?> binder = Class.forName("android.os.IBinder");
            Object specs = SC.getMethod("getDesiredDisplayModeSpecs", binder).invoke(null, token);
            if (specs == null) throw new IllegalStateException("no desired mode specs");
            log("the display's mode specs as found: " + specs);
            specs.getClass().getField("defaultMode").setInt(specs, id);
            try { specs.getClass().getField("allowGroupSwitching").setBoolean(specs, true); } catch (NoSuchFieldException older) { /* Android 11 */ }
            for (String name : new String[]{"primaryRanges", "appRequestRanges"}) {
                try {
                    Object ranges = specs.getClass().getField(name).get(specs);
                    for (String part : new String[]{"physical", "render"}) {
                        Object range = ranges.getClass().getField(part).get(ranges);
                        range.getClass().getField("min").setFloat(range, 0f);
                        range.getClass().getField("max").setFloat(range, (float) hz);
                    }
                } catch (NoSuchFieldException older) {
                    // Android 13 and earlier: four floats on the specs themselves
                    String prefix = name.equals("primaryRanges") ? "primaryRefreshRate" : "appRequestRefreshRate";
                    specs.getClass().getField(prefix + "Min").setFloat(specs, 0f);
                    specs.getClass().getField(prefix + "Max").setFloat(specs, (float) hz);
                }
            }
            Object set;
            try {
                set = SC.getMethod("setDesiredDisplayModeSpecs", binder, specs.getClass()).invoke(null, token, specs);
            } catch (NoSuchMethodException arrayForm) {
                // The S25 Ultra's Android 16 (One UI 8.5) takes the specs as an array: setDesiredDisplayModeSpecs(IBinder,
                // DesiredDisplayModeSpecs[]); getDesiredDisplayModeSpecs(IBinder) is unchanged (2026-11-18).
                Object array = java.lang.reflect.Array.newInstance(specs.getClass(), 1);
                java.lang.reflect.Array.set(array, 0, specs);
                set = SC.getMethod("setDesiredDisplayModeSpecs", binder, array.getClass()).invoke(null, token, array);
            }
            if (set instanceof Boolean && !((Boolean) set)) throw new IllegalStateException("surfaceflinger refused the mode specs");
            Object now = SC.getMethod("getDesiredDisplayModeSpecs", binder).invoke(null, token);
            float max = primaryMax(now);
            log("asked surfaceflinger for the native mode (id " + id + ", up to " + hz + " Hz); the specs now: " + now);
            // surfaceflinger answers yes and keeps its specs while its debug mode switch (transaction 1035) holds a mode
            if (max >= 0 && max < hz - 0.5f) return forceMode(id, hz);
            return true;
        } catch (Throwable refused) {
            log("the native mode could not be asked for (" + refused + ")");
            return forceMode(id, hz);
        }
    }

    /** The upper end of the specs' primary physical range, or -1 when the object has none this code knows. */
    private static float primaryMax(Object specs) {
        try {
            Object ranges = specs.getClass().getField("primaryRanges").get(specs);
            Object range = ranges.getClass().getField("physical").get(ranges);
            return range.getClass().getField("max").getFloat(range);
        } catch (Throwable newer) {
            try { return specs.getClass().getField("primaryRefreshRateMax").getFloat(specs); }
            catch (Throwable unknown) { return -1f; }
        }
    }

    /**
     * The last way to the native mode when the specs cannot be written: surfaceflinger's debug transaction 1035, which
     * sets one mode and holds it (both ranges at its rate) until surfaceflinger restarts, as the return does. Root may
     * send it (`service call SurfaceFlinger 1035 i32 ID` does the same).
     */
    private static boolean forceMode(int id, int hz) {
        Object data = null, reply = null;
        Class<?> parcel = null;
        try {
            Object flinger = Class.forName("android.os.ServiceManager").getMethod("getService", String.class).invoke(null, "SurfaceFlinger");
            if (flinger == null) throw new IllegalStateException("no SurfaceFlinger service");
            Class<?> ib = Class.forName("android.os.IBinder");
            parcel = Class.forName("android.os.Parcel");
            data = parcel.getMethod("obtain").invoke(null);
            reply = parcel.getMethod("obtain").invoke(null);
            parcel.getMethod("writeInterfaceToken", String.class).invoke(data, ib.getMethod("getInterfaceDescriptor").invoke(flinger));
            parcel.getMethod("writeInt32", int.class).invoke(data, id);
            Object sent = ib.getMethod("transact", int.class, parcel, parcel, int.class).invoke(flinger, 1035, data, reply, 0);
            log("surfaceflinger's debug mode switch to mode " + id + " (" + hz + " Hz): " + (Boolean.TRUE.equals(sent) ? "sent" : "refused"));
            return Boolean.TRUE.equals(sent);
        } catch (Throwable refused) {
            log("surfaceflinger's debug mode switch failed too (" + refused + "): the panel keeps its refresh rate");
            return false;
        } finally {
            for (Object p : new Object[]{data, reply}) if (p != null) quiet(p, "recycle");
        }
    }

    /** Where the physical displays' ids and tokens come from: DisplayControl (Android 14+), else SurfaceControl. */
    private static Class<?> displayCalls;

    private static long[] displayIds() throws Exception {
        return (long[]) displayCalls.getMethod("getPhysicalDisplayIds").invoke(null);
    }

    private static Object displayToken(long id) throws Exception {
        return displayCalls.getMethod("getPhysicalDisplayToken", long.class).invoke(null, id);
    }

    /** --panel: which of a folding phone's screens, "inner" or "cover"; null = the first, as before there was a choice. */
    private static String wantPanel;

    /**
     * Which of the phone's panels --panel means, by their native sizes (width * height): the inner screen is the largest,
     * the cover screen the smallest; a tie keeps the first. 0 with one panel or no wish.
     */
    static int choose(long[] areas, String want) {
        if (want == null || areas.length < 2) return 0;
        int at = 0;
        for (int i = 1; i < areas.length; i++)
            if (want.equals("cover") ? areas[i] < areas[at] : areas[i] > areas[at]) at = i;
        return at;
    }

    /**
     * One of the phone's own panels, not a monitor on the USB-C port: the first display, as it always was, and any other
     * that surfaceflinger calls internal (a folding phone's second panel, which is no monitor for the guest).
     */
    private static boolean phonePanel(long id) {
        try {
            if (id == displayIds()[0]) return true;
            Object info;
            try { info = SC.getMethod("getStaticDisplayInfo", long.class).invoke(null, id); }
            catch (NoSuchMethodException older) { info = SC.getMethod("getStaticDisplayInfo", Class.forName("android.os.IBinder")).invoke(null, displayToken(id)); }
            return info.getClass().getField("isInternal").getBoolean(info);
        } catch (Throwable unreadable) {
            return false;
        }
    }

    /**
     * The panel the guest shows on: the first, or with --panel the one chosen among a folding phone's. The one chosen gets
     * layer stack 0, where the layers are placed, and is switched on; the phone's other panel gets another stack, so the
     * guest shows on one screen only. The cover screen is lit only while the phone is folded: surfaceflinger may refuse to
     * light it otherwise, and says nothing.
     */
    private static Object[] among() throws Exception {
        long[] ids = displayIds();
        int count = 0;
        long[] own = new long[ids.length];
        if (wantPanel != null) for (long id : ids) if (phonePanel(id)) own[count++] = id;
        if (count < 2) {
            if (wantPanel != null) log("--panel " + wantPanel + ": this phone has one panel; it is used");
            return new Object[]{ids[0], displayToken(ids[0])};
        }
        Object[] tokens = new Object[count];
        long[] areas = new long[count];
        for (int i = 0; i < count; i++) {
            tokens[i] = displayToken(own[i]);
            try { int[] m = mode(own[i], tokens[i]); areas[i] = (long) m[3] * m[4]; log("panel " + own[i] + ": native " + m[3] + "x" + m[4]); }
            catch (Throwable unreadable) { log("panel " + own[i] + ": modes not readable (" + unreadable + ")"); }
        }
        int at = choose(areas, wantPanel);
        log("--panel " + wantPanel + ": panel " + own[at] + " of " + count);
        try {
            Class<?> binder = Class.forName("android.os.IBinder");
            Object t = TX.getConstructor().newInstance();
            for (int i = 0; i < count; i++)
                TX.getMethod("setDisplayLayerStack", binder, int.class).invoke(t, tokens[i], i == at ? 0 : OTHER_PANEL_STACK);
            TX.getMethod("apply").invoke(t);
            boolean on = false;
            for (Class<?> calls : new Class<?>[]{SC, displayCalls}) {
                try { calls.getMethod("setDisplayPowerMode", binder, int.class).invoke(null, tokens[at], 2); on = true; break; }
                catch (Throwable notHere) { /* the other class */ }
            }
            log("panel " + own[at] + " has the layers" + (on ? " and is switched on" : "; its power is left as it is"));
        } catch (Throwable refused) {
            log("the panel could not be given the layers (" + refused + "): the guest shows where the layers already are");
        }
        return new Object[]{own[at], tokens[at]};
    }

    /** The layer stack of a folding phone's panel that is not used: nothing is placed on it. */
    private static final int OTHER_PANEL_STACK = 0x41534f;

    /** The built-in display: {Long id, IBinder token}. */
    private static Object[] display() throws Exception {
        try {
            // Android 14 and later: the calls moved to DisplayControl in services.jar (scrcpy's way in).
            String jars = System.getenv("SYSTEMSERVERCLASSPATH");
            if (jars == null || jars.isEmpty()) jars = "/system/framework/services.jar";
            ClassLoader loader = (ClassLoader) Class.forName("dalvik.system.PathClassLoader")
                .getConstructor(String.class, ClassLoader.class).newInstance(jars, ClassLoader.getSystemClassLoader());
            Class<?> control = loader.loadClass("com.android.server.display.DisplayControl");
            Method load = Runtime.class.getDeclaredMethod("loadLibrary0", Class.class, String.class);
            load.setAccessible(true);
            load.invoke(Runtime.getRuntime(), control, "android_servers");
            displayCalls = control;
            return among();
        } catch (Throwable older) {
            displayCalls = SC;
            return among();
        }
    }

    // ---- a monitor as the guest's second display ------------------------------------------------------

    /** The id of the monitor reported at the start, and the id the display's setup was last applied to. */
    private static long monitorId = -1, monitorApplied = -1;

    /** The mode of a monitor on the USB-C port ({width, height, hz}, its active mode), or null when there is none. */
    private static int[] monitor() {
        try {
            for (long id : displayIds()) {
                if (phonePanel(id)) continue;
                int[] m = mode(id, displayToken(id));
                if (m[0] <= 0 || m[1] <= 0) continue;
                monitorId = id;
                log("monitor " + id + ": " + m[0] + "x" + m[1] + " at " + m[2] + " Hz: reported to xnuhost as a second display");
                return new int[]{m[0], m[1], m[2] > 0 ? m[2] : 60};
            }
        } catch (Throwable unreadable) {
            log("monitor: the displays are not readable (" + unreadable + ")");
        }
        return null;
    }

    /**
     * Powers a monitor on, gives it the external layer stack and a projection of its mode (nothing else of the framework does,
     * in a takeover). Run again when the monitor comes back after being unplugged: it is a new display then.
     */
    private static boolean prepareMonitor(Object tx, long id) {
        try {
            Object token = displayToken(id);
            int[] m = mode(id, token);
            Class<?> ib = Class.forName("android.os.IBinder");
            boolean on = false;
            for (Class<?> calls : new Class<?>[]{SC, displayCalls}) {
                try { calls.getMethod("setDisplayPowerMode", ib, int.class).invoke(null, token, 2); on = true; break; }
                catch (Throwable notHere) { /* the other class */ }
            }
            Class<?> rect = Class.forName("android.graphics.Rect");
            Object full = rect.getConstructor(int.class, int.class, int.class, int.class).newInstance(0, 0, m[0], m[1]);
            boolean stack = tx(tx, "setDisplayLayerStack", new Class<?>[]{ib, int.class}, token, EXTERNAL_STACK);
            boolean projection = tx(tx, "setDisplayProjection", new Class<?>[]{ib, int.class, rect, rect}, token, 0, full, full);
            tx(tx, "apply", new Class<?>[]{});
            log("monitor " + id + ": " + m[0] + "x" + m[1] + " at " + m[2] + " Hz, layer stack " + (stack ? "set" : "NOT SET") + ", projection "
                + (projection ? "set" : "NOT SET") + (on ? ", powered on" : ", power left as it is"));
            return stack && projection;
        } catch (Throwable failed) {
            log("monitor " + id + ": not set up (" + failed + ")");
            return false;
        }
    }

    /**
     * Connects to the second display's socket and shows its frames on a monitor: a root layer on the external stack, a black
     * background, and the frame's layer (a buffer queue filled from the frame's memfd by nRun, on its own thread) scaled to the
     * largest rectangle of the frame's aspect that fits the monitor, centred. The second display is there with a monitor on the
     * USB-C port or without (xnuhost's display2=auto): a second thread looks for one once a second, sets its display up when it
     * comes (again under another id), and tells xnuhost when one is plugged in or pulled; the guest hears that as a hot plug, and
     * macOS adds the display or takes it away as a Mac does. monitor: the one reported at the start (connected there), or null.
     * false: xnuhost serves no second display (older xnuhost, display2=off): nothing was made.
     */
    private static boolean startMonitor(String socket, final int[] monitor) {
        final String second = socket.endsWith("display.sock") ? socket.substring(0, socket.length() - "display.sock".length()) + "display2.sock" : socket + "2";
        // xnuhost listens on display2.sock before the panel's report and removes it before the hello when it makes no second display.
        if (!new java.io.File(second).exists()) return false;
        final long handle = nOpen(second, 3000);
        if (handle == 0) return false;
        if (!nHello(handle, 0, 0, 0, 0, 0, 0)) { nClose(handle); return false; }
        final int[] frame = nInfo(handle);
        log("second display: xnuhost's frame " + frame[0] + "x" + frame[1]
            + (monitor != null ? " for the monitor " + monitor[0] + "x" + monitor[1] : "; no monitor yet: it is shown on one when one is plugged in"));
        Thread show = new Thread(() -> {
            Object tx, root = null, back = null, backQueue = null, backSurface = null, layer = null, queue = null, surface = null;
            try {
                tx = TX.getConstructor().newInstance();
                root = layer("OneiOS monitor display");
                back = layer("OneiOS monitor background");
                backQueue = queue("OneiOS monitor background", back, frame[0], frame[1], RGBX_8888);   // scaled over the monitor (placeMonitor)
                backSurface = backQueue.getClass().getMethod("createSurface").invoke(backQueue);
                layer = layer("OneiOS monitor frame");
                queue = queue("OneiOS monitor frame", layer, frame[0], frame[1], BGRA_8888);
                surface = queue.getClass().getMethod("createSurface").invoke(queue);
                tx(tx, "setLayerStack", new Class<?>[]{SC, int.class}, root, EXTERNAL_STACK);
                tx(tx, "setLayer", new Class<?>[]{SC, int.class}, root, TOP);
                for (Object child : new Object[]{back, layer})
                    if (!tx(tx, "reparent", new Class<?>[]{SC, SC}, child, root)) log("second display: a layer could not be reparented under the root");
                tx(tx, "setLayer", new Class<?>[]{SC, int.class}, back, 0);
                tx(tx, "setLayer", new Class<?>[]{SC, int.class}, layer, 1);
                tx(tx, "setOpaque", new Class<?>[]{SC, boolean.class}, back, true);
                tx(tx, "setOpaque", new Class<?>[]{SC, boolean.class}, layer, true);      // the guest's X byte is not alpha
                for (Object part : new Object[]{root, back, layer})
                    if (!tx(tx, "show", new Class<?>[]{SC}, part)) tx(tx, "setVisibility", new Class<?>[]{SC, boolean.class}, part, true);
                tx(tx, "apply", new Class<?>[]{});
                Class<?> rect = Class.forName("android.graphics.Rect");
                Object canvas = backSurface.getClass().getMethod("lockCanvas", rect).invoke(backSurface, (Object) null);
                canvas.getClass().getMethod("drawColor", int.class).invoke(canvas, EXTERNAL_BACK);
                backSurface.getClass().getMethod("unlockCanvasAndPost", Class.forName("android.graphics.Canvas")).invoke(backSurface, canvas);
                // The monitor's display itself: whenever one comes (again under another id), its setup, the frame placed over it, and
                // xnuhost told; when it goes, xnuhost told that too.
                final Object watchTx = tx, watchBack = back, watchLayer = layer;
                Thread watch = new Thread(() -> {
                    boolean connected = monitor != null;              // what xnuhost holds: a monitor reported at the start is connected there
                    for (;;) {
                        try {
                            long found = -1;
                            for (long id : displayIds()) if (!phonePanel(id)) { found = id; break; }
                            if (found != -1 && found != monitorApplied) {
                                int[] m = mode(found, displayToken(found));      // a display listed before its modes are: the next second
                                if (m[0] > 0 && m[1] > 0 && prepareMonitor(watchTx, found)) {
                                    monitorApplied = found;
                                    placeMonitor(watchTx, watchBack, watchLayer, frame, m[0], m[1]);
                                    if (nMonitor(handle, m[0], m[1], m[2] > 0 ? m[2] : 60)) {
                                        if (!connected) log("monitor " + found + ": plugged in: xnuhost told, the guest gets it as a display of its own");
                                        connected = true;
                                    }
                                }
                            }
                            if (found == -1 && monitorApplied != -1) { log("monitor " + monitorApplied + ": gone"); monitorApplied = -1; }
                            if (found == -1 && connected && nMonitor(handle, 0, 0, 0)) {
                                connected = false;
                                log("second display: the monitor was pulled: xnuhost told, the guest takes the display away");
                            }
                        } catch (Throwable unreadable) { /* the next second */ }
                        try { Thread.sleep(1000); } catch (InterruptedException stop) { return; }
                    }
                }, "monitor display");
                watch.setDaemon(true);
                watch.start();
                int result = nRun(handle, surface, BGRA_8888);
                log("second display: the frames ended (" + result + ")");
            } catch (Throwable failed) {
                log("second display: not shown (" + failed + ")");
            } finally {
                try {
                    Object gone = TX.getConstructor().newInstance();
                    for (Object l : new Object[]{layer, back, root})
                        if (l != null && !tx(gone, "remove", new Class<?>[]{SC}, l)) tx(gone, "hide", new Class<?>[]{SC}, l);
                    tx(gone, "apply", new Class<?>[]{});
                } catch (Throwable ignored) { }
                for (Object s : new Object[]{surface, backSurface}) if (s != null) quiet(s, "release");
                for (Object q : new Object[]{queue, backQueue}) if (q != null) quiet(q, "destroy");
                nClose(handle);
            }
        }, "monitor frames");
        show.setDaemon(true);
        show.start();
        return true;
    }

    /** The frame (scaled to the largest rectangle of its aspect, centred) and the black background over a monitor of mw x mh. */
    private static void placeMonitor(Object tx, Object back, Object layer, int[] frame, int mw, int mh) {
        int[] fit = nFit(frame[0], frame[1], mw, mh);
        Class<?> f4 = float.class;
        tx(tx, "setMatrix", new Class<?>[]{SC, f4, f4, f4, f4}, back, mw / (float) frame[0], 0f, 0f, mh / (float) frame[1]);
        tx(tx, "setPosition", new Class<?>[]{SC, f4, f4}, back, 0f, 0f);
        float s = fit[2] / (float) frame[0];
        if (!tx(tx, "setMatrix", new Class<?>[]{SC, f4, f4, f4, f4}, layer, s, 0f, 0f, s)) log("second display: the frame could not be scaled");
        tx(tx, "setPosition", new Class<?>[]{SC, f4, f4}, layer, (float) fit[0], (float) fit[1]);
        tx(tx, "apply", new Class<?>[]{});
        log("second display: the frame at " + fit[0] + "," + fit[1] + " " + fit[2] + "x" + fit[3] + " of the monitor's " + mw + "x" + mh
            + (fit[2] == frame[0] && fit[3] == frame[1] ? " (1:1)" : " (scaled)"));
    }

    // ---- an external display (a monitor on USB-C: DisplayPort alt mode) ----------------------------------

    /** The layer stack the external display shows; the built-in display's is 0. */
    private static final int EXTERNAL_STACK = 0x4f45;

    /**
     * In a takeover nothing of the framework is left to take a monitor that is plugged in: surfaceflinger and the
     * composer still get its hotplug (the DisplayPort connector of the SoC's DRM device) and make a second physical
     * display, but its layer stack, projection and power are system_server's (DisplayManager) to set, and it stays
     * dark. This thread looks for a physical display other than the built-in one once a second; when one comes it
     * powers it on, gives it a layer stack of its own and a projection of its active mode, and puts a mirror of the
     * guest's layer there (SurfaceControl.mirrorSurface: surfaceflinger draws the same buffers twice, no copy here),
     * scaled to the largest rectangle of the frame's aspect, centred, black around it. When it goes, the mirror goes.
     */
    private static void watchExternal(Object layer, int frameWidth, int frameHeight) {
        try { displayIds(); } catch (Throwable unreadable) { log("external display: the displays are not readable (" + unreadable + "): not watched"); return; }
        Thread watch = new Thread(() -> {
            long shown = -1;
            int tries = 0;
            Object tx;
            try { tx = TX.getConstructor().newInstance(); } catch (Throwable none) { return; }
            for (;;) {
                long found = -1;
                try {
                    for (long id : displayIds()) if (!phonePanel(id)) { found = id; break; }
                } catch (Throwable unreadable) { found = shown; }
                if (found != shown) {
                    if (externalParts != null) {
                        dropExternal(tx);
                        log("external display " + shown + ": gone, its mirror removed");
                    }
                    boolean up = found != -1 && showExternal(tx, found, layer, frameWidth, frameHeight);
                    // a display that is listed before its modes are: tried again for a few seconds
                    if (found == -1 || up || ++tries >= 5) { shown = found; tries = 0; }
                }
                try { Thread.sleep(1000); } catch (InterruptedException stop) { return; }
            }
        }, "external display");
        watch.setDaemon(true);
        watch.start();
        log("external display: watching for a monitor");
    }

    private static boolean showExternal(Object tx, long id, Object layer, int frameWidth, int frameHeight) {
        try {
            Object token = displayToken(id);
            int[] m = mode(id, token);
            int w = m[0], h = m[1];
            log("external display " + id + ": active mode " + w + "x" + h + " at " + m[2] + " Hz (largest " + m[3] + "x" + m[4] + " at " + m[5] + " Hz)");
            Class<?> ib = Class.forName("android.os.IBinder");
            // POWER_MODE_NORMAL (2): what DisplayManager's LocalDisplayAdapter asks for a display it turns on
            boolean on = false;
            for (Class<?> calls : new Class<?>[]{SC, displayCalls}) {
                try { calls.getMethod("setDisplayPowerMode", ib, int.class).invoke(null, token, 2); on = true; break; }
                catch (Throwable notHere) { /* the other class */ }
            }
            if (!on) log("external display " + id + ": no setDisplayPowerMode here: its power is left as surfaceflinger has it");
            Class<?> rect = Class.forName("android.graphics.Rect");
            Object full = rect.getConstructor(int.class, int.class, int.class, int.class).newInstance(0, 0, w, h);
            if (!tx(tx, "setDisplayLayerStack", new Class<?>[]{ib, int.class}, token, EXTERNAL_STACK))
                log("external display " + id + ": its layer stack could not be set");
            if (!tx(tx, "setDisplayProjection", new Class<?>[]{ib, int.class, rect, rect}, token, 0, full, full))
                log("external display " + id + ": its projection could not be set");
            // The parts: a root layer on the external stack (a BLAST layer with no buffer of its own: a parent only), under it
            // the background (the bars) and the mirror. surfaceflinger makes a mirror offscreen (mirrorLayer: not added to
            // the root list), so a layer stack set on the mirror itself shows nothing (run 1, 2026-12-01: the monitor had a
            // signal and stayed black): it has to be reparented under a layer that is on screen, as WindowManager does.
            Object root = layer("OneiOS external display");
            Object back = layer("OneiOS external background");
            Object backQueue = queue("OneiOS external background", back, w, h, RGBX_8888);
            Object backSurface = backQueue.getClass().getMethod("createSurface").invoke(backQueue);
            Object mirror = SC.getMethod("mirrorSurface", SC).invoke(null, layer);
            externalParts = new Object[]{root, back, backQueue, backSurface, mirror};
            Class<?> f4 = float.class;
            tx(tx, "setLayerStack", new Class<?>[]{SC, int.class}, root, EXTERNAL_STACK);
            tx(tx, "setLayer", new Class<?>[]{SC, int.class}, root, TOP);
            if (!tx(tx, "reparent", new Class<?>[]{SC, SC}, back, root)) log("external display " + id + ": the background could not be reparented");
            if (!tx(tx, "reparent", new Class<?>[]{SC, SC}, mirror, root)) log("external display " + id + ": the mirror could not be reparented");
            tx(tx, "setLayer", new Class<?>[]{SC, int.class}, back, 0);
            tx(tx, "setLayer", new Class<?>[]{SC, int.class}, mirror, 1);
            tx(tx, "setOpaque", new Class<?>[]{SC, boolean.class}, back, true);
            int[] fit = nFit(frameWidth, frameHeight, w, h);
            float s = fit[2] / (float) frameWidth;
            tx(tx, "setMatrix", new Class<?>[]{SC, f4, f4, f4, f4}, mirror, s, 0f, 0f, s);
            tx(tx, "setPosition", new Class<?>[]{SC, f4, f4}, mirror, (float) fit[0], (float) fit[1]);
            for (Object part : new Object[]{root, back, mirror})
                if (!tx(tx, "show", new Class<?>[]{SC}, part)) tx(tx, "setVisibility", new Class<?>[]{SC, boolean.class}, part, true);
            tx(tx, "apply", new Class<?>[]{});
            Class<?> rectClass = Class.forName("android.graphics.Rect");
            Object canvas = backSurface.getClass().getMethod("lockCanvas", rectClass).invoke(backSurface, (Object) null);
            canvas.getClass().getMethod("drawColor", int.class).invoke(canvas, EXTERNAL_BACK);
            backSurface.getClass().getMethod("unlockCanvasAndPost", Class.forName("android.graphics.Canvas")).invoke(backSurface, canvas);
            log("external display " + id + ": the guest's picture mirrored at " + fit[0] + "," + fit[1] + " " + fit[2] + "x" + fit[3]
                + " of " + w + "x" + h + " under a root layer on stack " + EXTERNAL_STACK + (on ? ", powered on" : ""));
            return true;
        } catch (Throwable failed) {
            log("external display " + id + ": not used (" + failed + ")");
            dropExternal(tx);               // what was made of it before the failure
            return false;
        }
    }

    /** The external display's parts (root, background, its queue and surface, mirror), for the removal; null: none. */
    private static volatile Object[] externalParts;
    /** The colour of the bars beside the picture, where the monitor's shape is not the frame's. */
    private static final int EXTERNAL_BACK = 0xff000000;

    private static void dropExternal(Object tx) {
        Object[] parts = externalParts;
        externalParts = null;
        if (parts == null) return;
        for (int i : new int[]{4, 1, 0})
            if (!tx(tx, "remove", new Class<?>[]{SC}, parts[i])) tx(tx, "hide", new Class<?>[]{SC}, parts[i]);
        tx(tx, "apply", new Class<?>[]{});
        quiet(parts[3], "release");
        quiet(parts[2], "destroy");
    }

    /**
     * {active width, height, the highest refresh rate among the modes of that size;
     *  native width, height, its highest refresh rate, the id of the native mode at that rate}.
     * The native mode is the largest the panel has, not the one it is in.
     */
    private static int[] mode(long id, Object token) throws Exception {
        Object info;
        try { info = SC.getMethod("getDynamicDisplayInfo", long.class).invoke(null, id); }
        catch (NoSuchMethodException older) { info = SC.getMethod("getDynamicDisplayInfo", Class.forName("android.os.IBinder")).invoke(null, token); }
        int active = info.getClass().getField("activeDisplayModeId").getInt(info);
        Object[] modes = (Object[]) info.getClass().getField("supportedDisplayModes").get(info);
        int count = modes.length;
        int[] ids = new int[count], widths = new int[count], heights = new int[count], rates = new int[count];
        for (int i = 0; i < count; i++) {
            Object m = modes[i];
            ids[i] = m.getClass().getField("id").getInt(m);
            widths[i] = m.getClass().getField("width").getInt(m);
            heights[i] = m.getClass().getField("height").getInt(m);
            float rate;
            try { rate = m.getClass().getField("peakRefreshRate").getFloat(m); }
            catch (NoSuchFieldException older) { rate = m.getClass().getField("refreshRate").getFloat(m); }
            rates[i] = Math.round(rate);
        }
        int[] picked = pick(ids, widths, heights, rates, active);
        if (picked == null) throw new IllegalStateException("no active mode");
        return picked;
    }

    /** The choice among the modes, apart from the framework (see mode()); null without the active mode. */
    static int[] pick(int[] ids, int[] widths, int[] heights, int[] rates, int active) {
        int width = 0, height = 0;
        for (int i = 0; i < ids.length; i++) if (ids[i] == active) { width = widths[i]; height = heights[i]; }
        if (width <= 0 || height <= 0) return null;
        int best = 0, nativeAt = -1;
        for (int i = 0; i < ids.length; i++) {
            if (widths[i] == width && heights[i] == height && rates[i] > best) best = rates[i];
            if (widths[i] <= 0 || heights[i] <= 0) continue;
            long area = (long) widths[i] * heights[i], most = nativeAt < 0 ? 0 : (long) widths[nativeAt] * heights[nativeAt];
            if (nativeAt < 0 || area > most || (area == most && widths[i] == widths[nativeAt] && rates[i] > rates[nativeAt])) nativeAt = i;
        }
        return new int[]{width, height, best, widths[nativeAt], heights[nativeAt], rates[nativeAt], ids[nativeAt]};
    }
}
