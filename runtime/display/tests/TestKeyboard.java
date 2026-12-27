// SPDX-License-Identifier: MIT
// TestKeyboard STATES OUTDIR [BACKGROUND.png]: AsoftKeyboard's reading and drawing on the host's JVM (android.graphics on AWT,
// tests/awt). STATES is test_asoft_osk 3120x1440's output (hidden, "----", shown with command latched). Writes what the phone would
// show, per style, over the background: keyboard-<style>.png and button.png.
import android.graphics.Canvas;
import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import javax.imageio.ImageIO;

public final class TestKeyboard {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) {
            failures++;
            System.out.println("FAIL: " + what);
        }
    }

    public static void main(String[] args) throws Exception {
        String[] states = new String(Files.readAllBytes(new File(args[0]).toPath()), StandardCharsets.UTF_8).split("----\n");
        AsoftKeyboard.State hidden = AsoftKeyboard.parse(states[0]), shown = AsoftKeyboard.parse(states[1]);
        check(hidden != null && !hidden.shown && hidden.button != null && hidden.keys.isEmpty(), "the hidden state is read");
        check(shown != null && shown.shown && shown.keys.size() == 77 && shown.panel != null, "the shown state is read, 77 keys");
        check(AsoftKeyboard.parse("") == null && AsoftKeyboard.parse("asoft-osk 2 1 1 0 0 b") == null
              && AsoftKeyboard.parse("asoft-osk 1 3120 1440 1 0 b\npanel 0 0 x 9\n") == null
              && AsoftKeyboard.parse("asoft-osk 1 3120 1440 1 0 b\n") == null, "what is not a state is refused");
        int latched = 0, spaces = 0;
        for (AsoftKeyboard.Key k : shown.keys) {
            if (k.state == 2) latched++;
            if (k.label.isEmpty() && k.kind == AsoftKeyboard.PLAIN && k.w > 500) spaces++;
            for (String s : new String[]{k.label, k.sub})
                if (!(k.kind == AsoftKeyboard.MISSION || k.kind == AsoftKeyboard.SPOTLIGHT || k.kind == AsoftKeyboard.MODE
                      || k.kind == AsoftKeyboard.HIDE || k.kind == AsoftKeyboard.MOVE))
                    for (char c : s.toCharArray()) check(AsoftGlyphs.CHARS.indexOf(c) >= 0, "a glyph for U+" + Integer.toHexString(c));
        }
        check(latched == 1 && spaces == 1, "one latched key, one space bar");

        File out = new File(args[1]);
        out.mkdirs();
        BufferedImage screen = args.length > 2 ? ImageIO.read(new File(args[2])) : null;
        for (char style : new char[]{'a', 'b', 'c'}) {
            shown.style = style;
            BufferedImage layer = new BufferedImage(shown.panel[2], shown.panel[3], BufferedImage.TYPE_INT_ARGB);
            Canvas canvas = new Canvas(layer);
            AsoftKeyboard.draw(canvas, shown, 1, 1);
            check(canvas.shapes > 300, "style " + style + " draws its keys and legends (" + canvas.shapes + " shapes)");
            check((layer.getRGB(2, layer.getHeight() / 2) >>> 24) > 100, "the panel is filled");
            ImageIO.write(over(screen, shown.frameWidth, shown.frameHeight, layer, shown.panel[0], shown.panel[1]), "png",
                          new File(out, "keyboard-" + style + ".png"));
        }
        // Half the size: the drawing is scaled with the frame.
        BufferedImage half = new BufferedImage(shown.panel[2] / 2, shown.panel[3] / 2, BufferedImage.TYPE_INT_ARGB);
        AsoftKeyboard.draw(new Canvas(half), shown, 0.5f, 0.5f);
        check((half.getRGB(half.getWidth() - 2, half.getHeight() - 2) >>> 24) > 100, "half size reaches the corner");

        int size = hidden.button[2];
        BufferedImage button = new BufferedImage(size, size, BufferedImage.TYPE_INT_ARGB);
        AsoftKeyboard.draw(new Canvas(button), hidden, 1, 1);
        check((button.getRGB(1, 1) >>> 24) == 0 && (button.getRGB(size / 2, size / 6) >>> 24) > 100, "the button is round");
        ImageIO.write(over(screen, hidden.frameWidth, hidden.frameHeight, button, hidden.button[0], hidden.button[1]), "png",
                      new File(out, "button.png"));
        System.out.println("TestKeyboard: " + checks + " checks, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }

    private static BufferedImage over(BufferedImage screen, int width, int height, BufferedImage layer, int x, int y) {
        BufferedImage whole = new BufferedImage(width, height, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = whole.createGraphics();
        if (screen != null) g.drawImage(screen, 0, 0, width, height, null);
        else {
            g.setColor(new Color(0x40607a));
            g.fillRect(0, 0, width, height);
        }
        g.drawImage(layer, x, y, null);
        g.dispose();
        return whole;
    }
}
