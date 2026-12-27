// SPDX-License-Identifier: MIT
// The display helper's Java half: a root, framework-independent SurfaceControl layer on the built-in
// display (the pattern of the OneOS fork's OneOSBootStatus, which draws while system_server is down).
// Run by app_process through bin/oneios-display; only surfaceflinger has to be running.
// Every android.* class is reached by reflection, so this compiles with a JDK alone and a method a
// release renamed is a fallback here, not a build error. The socket, the mapped frame and the copy
// into the layer's buffers are native (src/jni.rs).

import java.lang.reflect.Array;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;

public final class OneiOSDisplay {
    private static native long nOpen(String socket, int waitMs);
    private static native boolean nHello(long handle, int width, int height, int hz, boolean direct);
    private static native int[] nInfo(long handle);                    // width, height, stride, format
    private static native int[] nFit(int sw, int sh, int dw, int dh);  // x, y, w, h
    private static native int[] nBuffer(int frameFormat);              // buffer format, dataspace
    // ready: SESSION/ready with --session (the first post waits for it: src/xhd/mod.rs hold_first), null with --socket
    private static native int nRun(long handle, Object surface, Object layer, int format, int dataspace, String ready);
    private static native void nClose(long handle);

    private static final int RGBX_8888 = 2, BGRA_8888 = 5, RGBA_FP16 = 22;
    private static final int FRAME_BGRX = 1, FRAME_RGBA16F = 2;        // the hello's formats (src/xhd/mod.rs)
    // --dataspace's names and values (ADataSpace; src/xhd/mod.rs). -1: the frame format's own (auto).
    private static final String[] DATASPACE_NAMES = {"auto", "unknown", "srgb", "p3", "scrgb", "scrgb-linear"};
    private static final int[] DATASPACES = {-1, 0, 142671872, 143261696, 411107328, 406913024};
    private static final int TOP = Integer.MAX_VALUE - 1;
    private static Class<?> SC, TX, DC;
    private static boolean dcTried;

    private static void log(String line) { System.err.println("oneios-display: " + line); }

    /** run()'s answer when xnuhost closed the socket without asking this helper to stop. */
    static final int CLOSED = 6;
    /** As many reconnections as xnuhost restarts the guest in place (XNUHOST_RESTARTS, session.rs guest_restart). */
    static final int RECONNECTS = 8;

    public static void main(String[] args) {
        int code;
        try {
            // A guest restart in place (iOS restarting itself, or its kernel starting the Data store over for a new
            // seed: the first boot of every new image) re-execs xnuhost, which closes this socket and makes it again.
            // The helper connects again instead of leaving: before 2026-11-25 it left, xnuhost found "no helper
            // connected within 10 s", and iOS ran on with nothing showing it (phone, v0.1.30, a new 27.2.1 image).
            // The return to One UI kills this process (oneios_return.sh); without that, nOpen's wait ends it.
            code = run(args);
            for (int again = 1; code == CLOSED && again <= RECONNECTS; again++) {
                log("xnuhost closed the socket without a stop: connecting again (" + again + " of " + RECONNECTS + "; a guest restart in place)");
                code = run(args);
            }
            if (code == CLOSED) code = 0;
        } catch (Throwable failure) { failure.printStackTrace(System.err); code = 5; }
        System.err.flush();
        System.exit(code);
    }

    private static int usage() {
        log("usage: oneios-display (--session DIR | --socket PATH) [--takeover] [--wait SECONDS] [--logical WxH]"
            + " [--hz N] [--format bgra|rgbx] [--dataspace auto|unknown|srgb|p3|scrgb|scrgb-linear] [--no-projection] [--no-direct]");
        return 2;
    }

    /** The value of a --dataspace name; -2 for a name that is not one. */
    static int dataspace(String name) {
        for (int i = 0; i < DATASPACE_NAMES.length; i++) if (DATASPACE_NAMES[i].equals(name)) return DATASPACES[i];
        return -2;
    }

    /**
     * The layer's buffer format for a frame format: the frame's own layout (B,G,R,A for 8-bit frames, or R,G,B,X when
     * --format rgbx asks; RGBA_FP16 for half floats, which no option narrows: the copy does that only when the phone
     * gives no such buffer). 0 for a frame format this helper does not know.
     */
    static int bufferFormat(int frameFormat, int asked) {
        if (frameFormat == FRAME_RGBA16F) return RGBA_FP16;
        if (frameFormat == FRAME_BGRX) return asked == RGBX_8888 ? RGBX_8888 : BGRA_8888;
        return 0;
    }

    private static int run(String[] args) throws Exception {
        String socket = null, lib = null, ready = null;
        int wait = 30, hz = 0, format = BGRA_8888, dataspace = -1;
        boolean takeover = false, projection = true, direct = true;
        int[] logical = null;
        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if (a.equals("--takeover")) { takeover = true; continue; }
            if (a.equals("--no-projection")) { projection = false; continue; }
            if (a.equals("--no-direct")) { direct = false; continue; }   // xnuhost copies every frame into the memfd, as before
            if (i + 1 >= args.length) return usage();
            String v = args[++i];
            if (a.equals("--session")) { socket = v + "/display.sock"; ready = v + "/ready"; }
            else if (a.equals("--socket")) { socket = v; ready = null; }
            else if (a.equals("--lib")) lib = v;
            else if (a.equals("--wait")) wait = Integer.parseInt(v);
            else if (a.equals("--hz")) hz = Integer.parseInt(v);
            else if (a.equals("--logical")) { String[] p = v.split("x"); logical = new int[]{Integer.parseInt(p[0]), Integer.parseInt(p[1])}; }
            else if (a.equals("--format")) format = v.equals("rgbx") ? RGBX_8888 : BGRA_8888;
            else if (a.equals("--dataspace")) { dataspace = dataspace(v); if (dataspace == -2) return usage(); }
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
        boolean known = panel[0] > 0 && panel[1] > 0;
        if (known) log("reporting the panel to xnuhost: " + panel[0] + "x" + panel[1] + " at " + panel[2] + " Hz");
        else log("reporting unknown panel dimensions; xnuhost will try DRM and the host profile");
        if (!nHello(handle, panel[0], panel[1], panel[2], direct)) { nClose(handle); return 3; }
        int[] guest = nInfo(handle);
        if (!known) panel = new int[]{guest[0], guest[1], panel[2]};
        int[] own = nBuffer(guest[3]);
        format = bufferFormat(guest[3], format);
        if (dataspace == -1) dataspace = own[1];
        log("guest frame " + guest[0] + "x" + guest[1] + ", stride " + guest[2] + ", format " + guest[3]
            + (guest[3] == FRAME_RGBA16F ? " (R,G,B,A half float, linear extended sRGB)" : " (B,G,R,X 8-bit sRGB)")
            + "; layer buffers in format " + format + ", dataspace " + Integer.toHexString(dataspace));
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
            queue = queue("OneiOS display", layer, guest[0], guest[1], format);
            surface = queue.getClass().getMethod("createSurface").invoke(queue);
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
            result = nRun(handle, surface, layer, format, dataspace, ready);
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
        // nRun: 0 xnuhost closed the socket (End::Closed), 1 asked to stop (End::Stopped), < 0 a failure.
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
        int[] mode = null;                 // pick(): active width, height, hz; native width, height, hz, id; active id
        try {
            Object[] display = display();
            token = display[1];
            mode = mode((Long) display[0], token);
            log("panel modes: active " + mode[0] + "x" + mode[1] + " (mode id " + mode[7] + ", up to " + mode[2] + " Hz), native "
                + mode[3] + "x" + mode[4] + " at " + mode[5] + " Hz (mode id " + mode[6] + ")");
            if (takeover) {
                // Asked in every takeover, not only when the size differs: One UI can leave the panel at its native
                // resolution with the refresh ranges capped at 60 Hz (Motion smoothness: Standard), which neither the
                // size nor the mode id shows (the port of orumanayurpanjayat-ux/OneiOS 84cb2ef).
                int[] requested = mode;
                boolean was = isRequestedMode(mode, requested);
                long displayId = (Long) display[0];
                Object displayToken = token;
                ModeReader reader = () -> mode(displayId, displayToken);
                // Samsung Android 17 needs a paired resolution-change transaction when moving between sizes,
                // even after it accepts the desired mode specs. Do not alter a hosted or refresh-only session.
                Class<?> binder = Class.forName("android.os.IBinder");
                boolean signal = project && (mode[0] != mode[3] || mode[1] != mode[4])
                    && signalResolutionChange(TX, binder, transaction, token, true);
                boolean asked;
                try {
                    asked = nativeMode(token, mode[6], mode[5]);
                    if (asked && signal) {
                        try {
                            projectMode(transaction, token, mode[3], mode[4], true);
                        } catch (Exception refused) {
                            log("the native display projection could not be staged (" + refused + ")");
                        }
                    }
                    if (asked && !was) {
                        mode = awaitMode(reader, mode, requested, signal ? 10 : 20, () -> Thread.sleep(50));
                    }
                } finally {
                    if (signal) signalResolutionChange(TX, binder, transaction, token, false);
                }
                if (asked && signal && !isRequestedMode(mode, requested)) {
                    // Some versions publish the mode only after the resolution-change flag is cleared.
                    mode = awaitMode(reader, mode, requested, 10, () -> Thread.sleep(50));
                }
                log(takeoverLine(mode, requested, asked, was));
            }
        } catch (Throwable unavailable) {
            log("the display's modes are not readable (" + unavailable + ")");
        }
        int hz = mode != null && mode[2] > 0 ? mode[2] : 120;
        if (project && token != null && mode != null) {
            try {
                // The active dimensions are authoritative; if the native mode was refused, restore
                // the previous size as well as the projection before placing the guest layer.
                // The physical mode can already be native while the old logical grid is still HD+.
                // Synchronize size even when the optional vendor handshake didn't run. If the mode
                // switch was refused, this also rolls back any speculative size to the observed one.
                projectMode(transaction, token, mode[0], mode[1], true);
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
        return new int[]{0, 0, hz};
    }

    @FunctionalInterface interface ModeReader { int[] read() throws Exception; }
    @FunctionalInterface interface WaitStep { void waitOnce() throws InterruptedException; }

    /** The requested mode is pinned to the original enumeration, not the largest in a transient smaller list. */
    static boolean isRequestedMode(int[] active, int[] wanted) {
        return active[0] == wanted[3] && active[1] == wanted[4] && active[7] == wanted[6];
    }

    /** Use the last valid active geometry when a mode switch is delayed or refused. */
    static int[] awaitMode(ModeReader reader, int[] active, int[] wanted, int tries, WaitStep wait)
            throws InterruptedException {
        for (int i = 0; i < tries && !isRequestedMode(active, wanted); i++) {
            wait.waitOnce();
            try {
                int[] next = reader.read();
                if (next != null) active = next;
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                throw interrupted;
            } catch (Exception transientModeList) {
                // The active ID can disappear while SurfaceFlinger republishes the mode list.
                // Keep polling within the original bound instead of advertising an unconfirmed size.
            }
        }
        return active;
    }

    static boolean signalResolutionChange(Class<?> tx, Class<?> binder, Object transaction, Object token, boolean start) {
        try {
            Method apply = tx.getMethod("apply");
            Method change = tx.getMethod("startChangeResolution", binder, boolean.class);
            change.invoke(transaction, token, start);
            try {
                apply.invoke(transaction);
            } catch (Exception refused) {
                if (start) { // An unsuccessful apply can still leave the flag staged on the transaction.
                    change.invoke(transaction, token, false);
                    apply.invoke(transaction);
                }
                throw refused;
            }
            return true;
        } catch (NoSuchMethodException older) {
            return false;
        } catch (Exception refused) {
            log("startChangeResolution(" + start + ") failed (" + refused + ")");
            return false;
        }
    }

    private static void projectMode(Object transaction, Object token, int width, int height, boolean setSize) throws Exception {
        applyProjection(TX, Class.forName("android.os.IBinder"), Class.forName("android.graphics.Rect"),
            transaction, token, width, height, setSize);
    }

    static void applyProjection(Class<?> tx, Class<?> binder, Class<?> rect,
            Object transaction, Object token, int width, int height, boolean setSize) throws Exception {
        Object full = rect.getConstructor(int.class, int.class, int.class, int.class).newInstance(0, 0, width, height);
        Method apply = tx.getMethod("apply");
        Method projection = tx.getMethod("setDisplayProjection", binder, int.class, rect, rect);
        if (setSize) {
            try {
                tx.getMethod("setDisplaySize", binder, int.class, int.class).invoke(transaction, token, width, height);
            } catch (NoSuchMethodException older) {
                // Only present on some Samsung releases. Projection can still work without it.
            } catch (Exception refused) {
                log("setDisplaySize failed (" + refused + ")");
            }
        }
        projection.invoke(transaction, token, 0, full, full);
        apply.invoke(transaction);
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
            String[] via = new String[1];
            Object set = invokeSetDesiredDisplayModeSpecs(binder, token, specs, via);
            if (set instanceof Boolean && !((Boolean) set)) throw new IllegalStateException("surfaceflinger refused the mode specs");
            log("asked surfaceflinger for the native mode (id " + id + ", up to " + hz + " Hz)"
                + (via[0] != null ? " via " + via[0] : ""));
            return true;
        } catch (Throwable refused) {
            log("the native mode could not be asked for (" + refused + ")");
            return false;
        }
    }

    /**
     * Calls SurfaceControl.setDesiredDisplayModeSpecs(IBinder, specs) first (Android 14-16 / S24 Ultra unchanged).
     * On NoSuchMethodException (Android 17 / One UI 9), falls back to declared (including non-public) static
     * overloads on SurfaceControl and DisplayControl (services.jar): (IBinder, specs), (IBinder, specs, boolean=false),
     * then (IBinder, specs[]) with the specs' displayToken set to the display's token (the SM-S938U's One UI 9.0, SDK
     * 37: emiliauh/OneiOS df01af70).
     */
    private static Object invokeSetDesiredDisplayModeSpecs(Class<?> binder, Object token, Object specs, String[] via) throws Exception {
        try {
            return SC.getMethod("setDesiredDisplayModeSpecs", binder, specs.getClass()).invoke(null, token, specs);
        } catch (NoSuchMethodException missing) {
            Class<?>[] targets = new Class<?>[]{SC, displayControl()};
            Object set = setModeSpecsFallback(targets, binder, token, specs, via);
            if (via[0] != null) return set;
            throw new NoSuchMethodException(missing.getMessage()
                + "; discovered setDesiredDisplayModeSpecs: " + describeDesiredModeSpecsSetters(targets));
        }
    }

    /**
     * The fallback overloads of setDesiredDisplayModeSpecs on `targets`, in order: (token, specs), (token, specs,
     * false), (token, {specs}) with specs.displayToken = token when the specs have that field. via[0] says which ran
     * (null: none was found, nothing called). Package-private for tests/TestModes.java.
     */
    static Object setModeSpecsFallback(Class<?>[] targets, Class<?> binder, Object token, Object specs, String[] via) throws Exception {
        Method m = findDesiredModeSpecsSetter(targets, binder, token, specs, 2, false);
        if (m != null) {
            via[0] = m.getDeclaringClass().getSimpleName() + "." + m.getName() + "(2 args)";
            m.setAccessible(true);
            return m.invoke(null, token, specs);
        }
        m = findDesiredModeSpecsSetter(targets, binder, token, specs, 3, false);
        if (m != null) {
            via[0] = m.getDeclaringClass().getSimpleName() + "." + m.getName() + "(3 args)";
            m.setAccessible(true);
            return m.invoke(null, token, specs, Boolean.FALSE);
        }
        m = findDesiredModeSpecsSetter(targets, binder, token, specs, 2, true);
        if (m != null) {
            via[0] = m.getDeclaringClass().getSimpleName() + "." + m.getName() + "(2 args, array)";
            try {
                specs.getClass().getField("displayToken").set(specs, token);
            } catch (NoSuchFieldException older) { /* specs before Android 17 have no displayToken */ }
            Object one = Array.newInstance(specs.getClass(), 1);
            Array.set(one, 0, specs);
            m.setAccessible(true);
            return m.invoke(null, token, one);
        }
        return null;
    }

    private static Method findDesiredModeSpecsSetter(Class<?>[] targets, Class<?> binder, Object token, Object specs, int arity, boolean array) {
        for (Class<?> cls : targets) {
            if (cls == null) continue;
            for (Method m : cls.getDeclaredMethods()) {
                if (!m.getName().equals("setDesiredDisplayModeSpecs")) continue;
                if (!Modifier.isStatic(m.getModifiers())) continue;
                Class<?>[] p = m.getParameterTypes();
                if (p.length != arity) continue;
                boolean ok0 = token != null ? p[0].isInstance(token) : p[0].isAssignableFrom(binder);
                boolean ok1 = array ? p[1].isArray() && p[1].getComponentType().isInstance(specs) : p[1].isInstance(specs);
                if (!ok0 || !ok1) continue;
                if (arity == 3 && p[2] != boolean.class && p[2] != Boolean.class) continue;
                return m;
            }
        }
        return null;
    }

    private static String describeDesiredModeSpecsSetters(Class<?>[] targets) {
        String exact = formatMethods(targets, true);
        if (!exact.isEmpty()) return exact;
        String related = formatMethods(targets, false);
        return related.isEmpty() ? "none" : "none (other *DisplayModeSpecs*: " + related + ")";
    }

    private static String formatMethods(Class<?>[] targets, boolean exactName) {
        StringBuilder sb = new StringBuilder();
        for (Class<?> cls : targets) {
            if (cls == null) continue;
            for (Method m : cls.getDeclaredMethods()) {
                String name = m.getName();
                if (exactName ? !name.equals("setDesiredDisplayModeSpecs") : !name.contains("DisplayModeSpecs")) continue;
                if (sb.length() > 0) sb.append("; ");
                sb.append(cls.getSimpleName()).append('.').append(name).append('(');
                Class<?>[] p = m.getParameterTypes();
                for (int i = 0; i < p.length; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(p[i].getName());
                }
                sb.append(')');
                if (!Modifier.isPublic(m.getModifiers())) sb.append(" [non-public]");
                if (!Modifier.isStatic(m.getModifiers())) sb.append(" [instance]");
            }
        }
        return sb.toString();
    }

    /** Loads com.android.server.display.DisplayControl from services.jar once (Android 14+). */
    private static Class<?> displayControl() {
        if (!dcTried) {
            dcTried = true;
            try {
                String jars = System.getenv("SYSTEMSERVERCLASSPATH");
                if (jars == null || jars.isEmpty()) jars = "/system/framework/services.jar";
                ClassLoader loader = (ClassLoader) Class.forName("dalvik.system.PathClassLoader")
                    .getConstructor(String.class, ClassLoader.class).newInstance(jars, ClassLoader.getSystemClassLoader());
                Class<?> control = loader.loadClass("com.android.server.display.DisplayControl");
                Method load = Runtime.class.getDeclaredMethod("loadLibrary0", Class.class, String.class);
                load.setAccessible(true);
                load.invoke(Runtime.getRuntime(), control, "android_servers");
                DC = control;
            } catch (Throwable unavailable) {
                DC = null;
            }
        }
        return DC;
    }

    /** The built-in display: {Long id, IBinder token}. */
    private static Object[] display() throws Exception {
        Class<?> control = displayControl();
        if (control != null) {
            try {
                // Android 14 and later: the calls moved to DisplayControl in services.jar (scrcpy's way in).
                long[] ids = (long[]) control.getMethod("getPhysicalDisplayIds").invoke(null);
                return new Object[]{ids[0], control.getMethod("getPhysicalDisplayToken", long.class).invoke(null, ids[0])};
            } catch (Throwable older) {
                // Fall back to SurfaceControl below.
            }
        }
        long[] ids = (long[]) SC.getMethod("getPhysicalDisplayIds").invoke(null);
        return new Object[]{ids[0], SC.getMethod("getPhysicalDisplayToken", long.class).invoke(null, ids[0])};
    }

    /**
     * {active width, height, the highest refresh rate among the modes of that size;
     *  native width, height, its highest refresh rate, the id of the native mode at that rate; the active mode's id}.
     * The native mode is the largest the panel has, not the one it is in.
     */
    private static int[] mode(long id, Object token) throws Exception {
        Object info;
        try { info = SC.getMethod("getDynamicDisplayInfo", long.class).invoke(null, id); }
        catch (NoSuchMethodException older) { info = SC.getMethod("getDynamicDisplayInfo", Class.forName("android.os.IBinder")).invoke(null, token); }
        if (!colourLogged) { colourLogged = true; colour(info); }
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

    private static boolean colourLogged;

    /**
     * What the panel says of its colours, read only (nothing is set): the colour mode One UI left it in, the modes
     * it has, and its HDR capabilities (the luminance surfaceflinger plans with). A layer of a wide dataspace may
     * make surfaceflinger pick another colour mode while the layer is shown; it goes back to its own choice when
     * the layer is gone, and the return restarts surfaceflinger.
     */
    private static void colour(Object info) {
        try {
            int active = info.getClass().getField("activeColorMode").getInt(info);
            int[] modes = (int[]) info.getClass().getField("supportedColorModes").get(info);
            StringBuilder list = new StringBuilder();
            for (int m : modes) list.append(list.length() > 0 ? "," : "").append(colourModeName(m));
            String line = "panel colour mode " + colourModeName(active) + " (of " + list + ")";
            try {
                Object hdr = info.getClass().getField("hdrCapabilities").get(info);
                if (hdr != null) {
                    int[] types = (int[]) hdr.getClass().getMethod("getSupportedHdrTypes").invoke(hdr);
                    float max = (Float) hdr.getClass().getMethod("getDesiredMaxLuminance").invoke(hdr);
                    float average = (Float) hdr.getClass().getMethod("getDesiredMaxAverageLuminance").invoke(hdr);
                    float min = (Float) hdr.getClass().getMethod("getDesiredMinLuminance").invoke(hdr);
                    line += "; HDR types " + java.util.Arrays.toString(types) + ", luminance max " + max + " nits, max average "
                        + average + ", min " + min;
                }
            } catch (Throwable noHdr) { line += "; HDR capabilities not readable (" + noHdr + ")"; }
            log(line);
        } catch (Throwable unavailable) {
            log("the panel's colour modes are not readable (" + unavailable + ")");
        }
    }

    /** Android's ColorMode values (graphics.common), by name where this helper knows them. */
    static String colourModeName(int mode) {
        switch (mode) {
            case 0: return "NATIVE";
            case 7: return "SRGB";
            case 8: return "ADOBE_RGB";
            case 9: return "DISPLAY_P3";
            case 10: return "BT2020";
            case 11: return "BT2100_PQ";
            case 12: return "BT2100_HLG";
            case 13: return "DISPLAY_BT2020";
            default: return Integer.toString(mode);
        }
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
        return new int[]{width, height, best, widths[nativeAt], heights[nativeAt], rates[nativeAt], ids[nativeAt], active};
    }

    /** pick()'s answer: the active mode is the native one, by id (the same size at a lower rate is another mode). */
    static boolean isNative(int[] mode) {
        return isRequestedMode(mode, mode);
    }

    /** Report the original requested target even if the mode list changed during the handoff. */
    static String takeoverLine(int[] mode, boolean asked, boolean was) {
        return takeoverLine(mode, mode, asked, was);
    }

    static String takeoverLine(int[] mode, int[] requested, boolean asked, boolean was) {
        String active = mode[0] + "x" + mode[1] + " (mode id " + mode[7] + ")";
        boolean sameSize = mode[0] == requested[3] && mode[1] == requested[4];
        String frame = sameSize ? "the frame is shown 1:1" : "the guest's frame is scaled to it";
        if (!asked) return "the native mode was not asked for: the panel stays at " + active + "; " + frame;
        if (isRequestedMode(mode, requested)) return "the panel is in its native mode " + active + ", refresh ranges open to " + requested[5] + " Hz"
            + (was ? " (it was already in that mode: only the ranges were asked for)" : "");
        return "the native mode (id " + requested[6] + ") is not active after 1 s: the panel stays at " + active + "; " + frame;
    }
}
