// Host test of the helper's choice among the panel's modes (OneiOSDisplay.pick): the native mode is the largest
// the panel has, at its highest rate, whatever mode One UI left active. Run by `make test`.
public final class TestModes {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) { failures++; System.out.println("FAIL " + what); }
    }

    // Stand-ins for DesiredDisplayModeSpecs and the SurfaceControl / DisplayControl of two Android releases.
    public static final class FakeSpecs {
        public Object displayToken;
    }

    static final class Android16 {
        static int calls;

        static boolean setDesiredDisplayModeSpecs(Object token, FakeSpecs specs) {
            calls++;
            return true;
        }
    }

    static final class Android17 {
        static FakeSpecs[] got;

        static boolean setDesiredDisplayModeSpecs(Object token, FakeSpecs[] specs) {
            got = specs;
            return true;
        }
    }

    public static final class FakeRect {
        final int width, height;
        public FakeRect(int left, int top, int right, int bottom) {
            width = right - left;
            height = bottom - top;
        }
    }

    public static class Android16Transaction {
        final java.util.List<String> calls = new java.util.ArrayList<>();
        public void setDisplayProjection(Object token, int rotation, FakeRect source, FakeRect destination) {
            calls.add("projection:" + source.width + "x" + source.height);
        }
        public void apply() {
            calls.add("apply");
        }
    }

    public static final class Samsung17Transaction extends Android16Transaction {
        public void startChangeResolution(Object token, boolean start) {
            calls.add("change:" + start);
        }
        public void setDisplaySize(Object token, int width, int height) {
            calls.add("size:" + width + "x" + height);
        }
    }

    private static void checkResolutionTransactions() throws Exception {
        Object token = new Object();
        Samsung17Transaction samsung = new Samsung17Transaction();
        Class<?> tx = Samsung17Transaction.class;
        check(OneiOSDisplay.signalResolutionChange(tx, Object.class, samsung, token, true), "Samsung resolution signal");
        OneiOSDisplay.applyProjection(tx, Object.class, FakeRect.class, samsung, token, 1440, 3120, true);
        check(OneiOSDisplay.signalResolutionChange(tx, Object.class, samsung, token, false), "Samsung resolution clear");
        OneiOSDisplay.applyProjection(tx, Object.class, FakeRect.class, samsung, token, 1080, 2340, true);
        check(samsung.calls.equals(java.util.List.of("change:true", "apply", "size:1440x3120", "projection:1440x3120", "apply",
            "change:false", "apply", "size:1080x2340", "projection:1080x2340", "apply")),
            "Samsung native-size staging and fallback restore both size and projection");
        Android16Transaction older = new Android16Transaction();
        check(!OneiOSDisplay.signalResolutionChange(Android16Transaction.class, Object.class, older, token, true),
            "no Samsung method: preserve the existing display path");
        OneiOSDisplay.applyProjection(Android16Transaction.class, Object.class, FakeRect.class, older, token, 1080, 2340, true);
        check(older.calls.equals(java.util.List.of("projection:1080x2340", "apply")), "projection still works without a size setter");
        samsung.calls.clear();
        OneiOSDisplay.applyProjection(tx, Object.class, FakeRect.class, samsung, token, 1080, 2340, false);
        check(samsung.calls.equals(java.util.List.of("projection:1080x2340", "apply")), "normal projection does not change display size");
    }

    private static void checkModeHandoff() throws Exception {
        // An S24-like HD+ start; a republished list briefly shows only HD+, then recovers its full native mode.
        int[] target = OneiOSDisplay.pick(new int[]{6, 2}, new int[]{720, 1440}, new int[]{1560, 3120},
            new int[]{120, 120}, 6);
        int[] restricted = OneiOSDisplay.pick(new int[]{6}, new int[]{720}, new int[]{1560}, new int[]{120}, 6);
        int[] selected = OneiOSDisplay.pick(new int[]{6, 2}, new int[]{720, 1440}, new int[]{1560, 3120},
            new int[]{120, 120}, 2);
        int[] calls = {0};
        int[] finalMode = OneiOSDisplay.awaitMode(() -> {
            switch (++calls[0]) {
                case 1: return restricted;
                case 2: throw new IllegalStateException("active ID missing during mode publication");
                default: return selected;
            }
        }, target, target, 4, () -> {});
        check(finalMode == selected && calls[0] == 3, "HD+ is not a false success; retry a transient read and confirm QHD+");
        check(OneiOSDisplay.takeoverLine(restricted, target, true, false).contains("id 2) is not active"),
            "fallback logs the originally requested mode, not the reduced list's largest mode");

        // A different panel: confirm its advertised native mode, never substitute Samsung dimensions.
        int[] mid = OneiOSDisplay.pick(new int[]{10, 11}, new int[]{1080, 1260}, new int[]{2400, 2800},
            new int[]{90, 90}, 10);
        int[] nativeOther = OneiOSDisplay.pick(new int[]{10, 11}, new int[]{1080, 1260}, new int[]{2400, 2800},
            new int[]{90, 90}, 11);
        check(OneiOSDisplay.awaitMode(() -> nativeOther, mid, mid, 2, () -> {}) == nativeOther,
            "1260x2800 is honored on a different phone");
        calls[0] = 0;
        check(OneiOSDisplay.awaitMode(() -> { calls[0]++; return restricted; }, target, target, 2, () -> {}) == restricted
                && calls[0] == 2, "refused transition is bounded and reports the valid active geometry");

        // An already-native physical mode can still have an HD+ logical grid. Synchronize both from
        // the confirmed physical size, regardless of whether the optional vendor signal ran.
        Samsung17Transaction tx = new Samsung17Transaction();
        OneiOSDisplay.applyProjection(Samsung17Transaction.class, Object.class, FakeRect.class,
            tx, new Object(), finalMode[0], finalMode[1], true);
        check(tx.calls.equals(java.util.List.of("size:1440x3120", "projection:1440x3120", "apply")),
            "always synchronize size and projection to the confirmed panel dimensions");
    }

    public static void main(String[] args) {
        // the S24 Ultra's kind of list: three sizes, several rates each; One UI at FHD+ (id 5)
        int[] ids = {1, 2, 3, 4, 5, 6, 7}, w = {1440, 1440, 1440, 1080, 1080, 720, 1080}, h = {3120, 3120, 3120, 2340, 2340, 1560, 2340},
              hz = {60, 120, 24, 60, 120, 120, 24};
        int[] p = OneiOSDisplay.pick(ids, w, h, hz, 5);
        check(p != null && p[0] == 1080 && p[1] == 2340 && p[2] == 120, "the active mode and its highest rate");
        check(p != null && p[3] == 1440 && p[4] == 3120 && p[5] == 120 && p[6] == 2, "the native mode at 120 Hz, by id");
        p = OneiOSDisplay.pick(ids, w, h, hz, 3);
        check(p != null && p[0] == 1440 && p[1] == 3120 && p[2] == 120 && p[6] == 2, "active at 24 Hz: same size, the 120 Hz mode");
        check(OneiOSDisplay.pick(ids, w, h, hz, 9) == null, "no active mode");
        p = OneiOSDisplay.pick(new int[]{4}, new int[]{1080}, new int[]{2340}, new int[]{60}, 4);
        check(p != null && p[3] == 1080 && p[4] == 2340 && p[5] == 60 && p[6] == 4, "one mode is its own native");
        check(p != null && p[7] == 4 && OneiOSDisplay.isNative(p), "one mode: active id, native");
        // the active mode's id: FHD+ is not native; 1440x3120 at 60 Hz (id 1) is the native size but not the native mode
        p = OneiOSDisplay.pick(ids, w, h, hz, 5);
        check(p != null && p[7] == 5 && !OneiOSDisplay.isNative(p), "FHD+ active: id 5, not native");
        p = OneiOSDisplay.pick(ids, w, h, hz, 1);
        check(p != null && p[7] == 1 && p[0] == 1440 && p[1] == 3120 && !OneiOSDisplay.isNative(p), "native size at 60 Hz: another mode");
        p = OneiOSDisplay.pick(ids, w, h, hz, 2);
        check(p != null && p[7] == 2 && OneiOSDisplay.isNative(p), "the native mode active");
        // the takeover's line (the request is made in every takeover; Motion smoothness Standard leaves id 2 with 60 Hz ranges)
        check(OneiOSDisplay.takeoverLine(p, true, true).equals("the panel is in its native mode 1440x3120 (mode id 2), refresh ranges open to 120 Hz"
              + " (it was already in that mode: only the ranges were asked for)"), "already native: only the ranges");
        check(OneiOSDisplay.takeoverLine(p, true, false).equals("the panel is in its native mode 1440x3120 (mode id 2), refresh ranges open to 120 Hz"),
              "switched to native");
        p = OneiOSDisplay.pick(ids, w, h, hz, 1);
        check(OneiOSDisplay.takeoverLine(p, true, false).equals("the native mode (id 2) is not active after 1 s: the panel stays at 1440x3120 (mode id 1);"
              + " the frame is shown 1:1"), "same size, another mode: not scaled");
        p = OneiOSDisplay.pick(ids, w, h, hz, 5);
        check(OneiOSDisplay.takeoverLine(p, false, false).equals("the native mode was not asked for: the panel stays at 1080x2340 (mode id 5);"
              + " the guest's frame is scaled to it"), "refused at FHD+: scaled");
        // the layer's buffers for the hello's formats, and --dataspace's names (src/xhd/mod.rs has the same values)
        check(OneiOSDisplay.bufferFormat(1, 5) == 5 && OneiOSDisplay.bufferFormat(1, 2) == 2, "8-bit frames: B,G,R,A, or R,G,B,X when asked");
        check(OneiOSDisplay.bufferFormat(2, 2) == 22 && OneiOSDisplay.bufferFormat(2, 5) == 22, "half-float frames: RGBA_FP16 whatever --format says");
        check(OneiOSDisplay.bufferFormat(3, 5) == 0, "an unknown frame format: no buffer");
        check(OneiOSDisplay.dataspace("auto") == -1 && OneiOSDisplay.dataspace("srgb") == 142671872 && OneiOSDisplay.dataspace("p3") == 143261696
              && OneiOSDisplay.dataspace("scrgb-linear") == 406913024 && OneiOSDisplay.dataspace("rec709") == -2, "dataspace names");
        check(OneiOSDisplay.colourModeName(9).equals("DISPLAY_P3") && OneiOSDisplay.colourModeName(0).equals("NATIVE")
              && OneiOSDisplay.colourModeName(42).equals("42"), "colour mode names");
        // setDesiredDisplayModeSpecs' fallbacks (Android 17 / One UI 9: an array of specs with displayToken set)
        try {
            Object token = new Object();
            FakeSpecs specs = new FakeSpecs();
            String[] via = new String[1];
            Object set = OneiOSDisplay.setModeSpecsFallback(new Class<?>[]{Android17.class}, Object.class, token, specs, via);
            check("Android17.setDesiredDisplayModeSpecs(2 args, array)".equals(via[0]) && Boolean.TRUE.equals(set)
                  && Android17.got != null && Android17.got.length == 1 && Android17.got[0] == specs && specs.displayToken == token,
                  "Android 17: the array overload, displayToken set");
            FakeSpecs older = new FakeSpecs();
            via[0] = null;
            set = OneiOSDisplay.setModeSpecsFallback(new Class<?>[]{null, Android16.class, Android17.class}, Object.class, token, older, via);
            check("Android16.setDesiredDisplayModeSpecs(2 args)".equals(via[0]) && Boolean.TRUE.equals(set) && Android16.calls == 1
                  && older.displayToken == null, "a (token, specs) overload first, displayToken untouched");
            via[0] = null;
            set = OneiOSDisplay.setModeSpecsFallback(new Class<?>[]{String.class}, Object.class, token, new FakeSpecs(), via);
            check(via[0] == null && set == null, "no overload: nothing called");
            checkResolutionTransactions(); checkModeHandoff();
        } catch (Exception e) {
            check(false, "display transaction test threw " + e);
        }
        System.out.println("display mode tests: " + checks + " checks, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
