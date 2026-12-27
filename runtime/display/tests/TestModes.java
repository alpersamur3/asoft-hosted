// Host test of the helper's choice among the panel's modes (OneiOSDisplay.pick): the native mode is the largest
// the panel has, at its highest rate, whatever mode One UI left active. Run by `make test`.
public final class TestModes {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) { failures++; System.out.println("FAIL " + what); }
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
        // a folding phone's two panels (the Z Fold4: inner 1812x2176, cover 904x2316), in either order
        long inner = 1812L * 2176, cover = 904L * 2316;
        check(OneiOSDisplay.choose(new long[]{inner, cover}, "cover") == 1 && OneiOSDisplay.choose(new long[]{cover, inner}, "cover") == 0, "the cover screen is the smaller panel");
        check(OneiOSDisplay.choose(new long[]{inner, cover}, "inner") == 0 && OneiOSDisplay.choose(new long[]{cover, inner}, "inner") == 1, "the inner screen is the larger panel");
        check(OneiOSDisplay.choose(new long[]{cover, inner}, null) == 0, "no wish: the first panel, as before");
        check(OneiOSDisplay.choose(new long[]{inner}, "cover") == 0, "one panel is the only choice");
        check(OneiOSDisplay.choose(new long[]{inner, inner}, "cover") == 0, "a tie keeps the first");
        System.out.println("display mode tests: " + checks + " checks, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
