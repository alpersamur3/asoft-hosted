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
    private static native long nOpen(String socket, int waitMs);
    private static native boolean nHello(long handle, int width, int height, int hz);
    private static native int[] nInfo(long handle);                    // width, height, stride, format
    private static native int[] nFit(int sw, int sh, int dw, int dh);  // x, y, w, h
    private static native int nRun(long handle, Object surface, int format);
    private static native int nRunRing(long handle, Object layer);     // RING_UNSUPPORTED: not here; nRun copies instead
    private static final int RING_UNSUPPORTED = -100;
    private static native void nClose(long handle);

    private static final int RGBX_8888 = 2, BGRA_8888 = 5;
    private static final int TOP = Integer.MAX_VALUE - 1;
    private static Class<?> SC, TX;

    private static void log(String line) { System.err.println("oneios-display: " + line); }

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
        log("usage: oneios-display (--session DIR | --socket PATH) [--takeover] [--wait SECONDS] [--logical WxH]"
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
        log("reporting the panel to xnuhost: " + panel[0] + "x" + panel[1] + " at " + panel[2] + " Hz");
        if (!nHello(handle, panel[0], panel[1], panel[2])) { nClose(handle); return 3; }
        int[] guest = nInfo(handle);
        log("guest frame " + guest[0] + "x" + guest[1] + ", stride " + guest[2]);
        if (hz <= 0) hz = panel[2];
        int[] fit = nFit(guest[0], guest[1], panel[0], panel[1]);
        log("panel " + panel[0] + "x" + panel[1] + " at " + hz + " Hz; the frame at " + fit[0] + "," + fit[1] + " " + fit[2] + "x" + fit[3]);

        Object back = null, backQueue = null, backSurface = null, layer = null, queue = null, surface = null;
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

    private static Object layer(String name) throws Exception {
        Object builder = Class.forName("android.view.SurfaceControl$Builder").getConstructor().newInstance();
        builder.getClass().getMethod("setName", String.class).invoke(builder, name);
        builder.getClass().getMethod("setBLASTLayer").invoke(builder);
        return builder.getClass().getMethod("build").invoke(builder);
    }

    private static Object queue(String name, Object layer, int width, int height, int format) throws Exception {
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
    private static void place(Object transaction, Object layer, int z) throws Exception {
        if (!tx(transaction, "setLayer", new Class<?>[]{SC, int.class}, layer, z)) throw new IllegalStateException("setLayer is gone");
        if (!tx(transaction, "setLayerStack", new Class<?>[]{SC, int.class}, layer, 0)) log("no setLayerStack: the layer stays on the default stack");
        if (!tx(transaction, "show", new Class<?>[]{SC}, layer)
            && !tx(transaction, "setVisibility", new Class<?>[]{SC, boolean.class}, layer, true))
            throw new IllegalStateException("the layer cannot be shown");
    }

    private static boolean tx(Object transaction, String name, Class<?>[] types, Object... args) {
        try { TX.getMethod(name, types).invoke(transaction, args); return true; }
        catch (Throwable missing) { return false; }
    }

    private static void quiet(Object target, String method) {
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
            long[] ids = (long[]) control.getMethod("getPhysicalDisplayIds").invoke(null);
            return new Object[]{ids[0], control.getMethod("getPhysicalDisplayToken", long.class).invoke(null, ids[0])};
        } catch (Throwable older) {
            long[] ids = (long[]) SC.getMethod("getPhysicalDisplayIds").invoke(null);
            return new Object[]{ids[0], SC.getMethod("getPhysicalDisplayToken", long.class).invoke(null, ids[0])};
        }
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
