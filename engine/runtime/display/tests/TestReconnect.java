// Host test of the helper's reconnection (OneiOSDisplay.runAgain): xnuhost closing the socket without a stop makes
// the helper connect again, up to RECONNECTS times, as xnuhost restarts the guest in place. Run by `make test`.
import java.util.concurrent.Callable;

public final class TestReconnect {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) { failures++; System.out.println("FAIL " + what); }
    }

    /** The exit code after a script of runs (the last one repeats), and how many runs there were. */
    private static int[] play(int... script) throws Exception {
        int[] calls = {0};
        Callable<Integer> once = () -> script[Math.min(calls[0]++, script.length - 1)];
        int code = OneiOSDisplay.runAgain(once);
        return new int[]{code, calls[0]};
    }

    public static void main(String[] args) throws Exception {
        int[] r = play(0);
        check(r[0] == 0 && r[1] == 1, "a run that ends by a stop (0): once, exit 0");
        r = play(3);
        check(r[0] == 3 && r[1] == 1, "a connect that failed (3): once, exit 3");
        r = play(OneiOSDisplay.CLOSED, 0);
        check(r[0] == 0 && r[1] == 2, "closed, then a stop: twice, exit 0");
        r = play(OneiOSDisplay.CLOSED);
        check(r[0] == 0 && r[1] == 1 + OneiOSDisplay.RECONNECTS, "closed for ever: 1 + RECONNECTS runs, exit 0");
        r = play(OneiOSDisplay.CLOSED, OneiOSDisplay.CLOSED, 4);
        check(r[0] == 4 && r[1] == 3, "closed twice, then a failure (4): three runs, exit 4");
        System.out.println("display reconnect tests: " + checks + " checks, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
