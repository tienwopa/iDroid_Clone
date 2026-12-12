// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * The phone's logical size and the pixels drawn per point, fixed for one boot.
 *
 * The width is the interface size chosen in the settings; the height follows this screen's
 * shape, so that iOS fills it edge to edge rather than being boxed into the iPhone's 390 x 844
 * with bars above and below (a Pixel 9 Pro, 1280 x 2856, takes 390 x 870). Never shorter than
 * the iPhone's own shape, whose Face ID layouts the firmware was made for (a wider screen keeps
 * that and bars at its sides), and never taller than 12:5 (ikernel's identity.cpp checks the same).
 */
final class PhoneDisplay {
    static final String PREFS = "phone-display", WIDTH = "points", SCALE = "scale";
    static final int[] WIDTHS = {320, 346, 390, 460, 520};
    final int points, scale, heightPoints, width, height;

    /** The iPhone's own shape (no screen to follow). */
    PhoneDisplay(int requested, int quality) {
        this(requested, quality, 0, 0);
    }

    /** As tall as a screen of screenWidth x screenHeight pixels takes it (either orientation). */
    PhoneDisplay(int requested, int quality, int screenWidth, int screenHeight) {
        int valid = 390;
        for (int w : WIDTHS) if (w == requested) valid = w;
        int s = quality == 2 ? 2 : 3;
        int shortSide = Math.min(screenWidth, screenHeight), longSide = Math.max(screenWidth, screenHeight);
        int hp = stockHeight(valid);
        if (shortSide > 0) {
            // Even in points, so both backing scales have the same layout and even pixels.
            hp = 2 * Math.round(valid * ((float) longSide / shortSide) / 2f);
            hp = Math.max(stockHeight(valid), Math.min(maxHeight(valid), hp));
            // A screen within a point of the iPhone's shape (19.5:9, most phones) keeps it: a
            // pixel or two of bar is not worth a display other than the firmware's own.
            if (hp - stockHeight(valid) <= 2) hp = stockHeight(valid);
        }
        points = valid;
        scale = s;
        heightPoints = hp;
        width = points * scale;
        height = heightPoints * scale;
    }

    /** Exactly these, already checked (parse). */
    private PhoneDisplay(int points, int scale, int heightPoints) {
        this.points = points;
        this.scale = scale;
        this.heightPoints = heightPoints;
        width = points * scale;
        height = heightPoints * scale;
    }

    /** The iPhone 13's shape (390 x 844) at this width, rounded in points to an even number. */
    static int stockHeight(int points) {
        return 2 * Math.round(points * 422f / 390f);
    }

    /** The tallest height in points taken at this width: 12:5, even. */
    static int maxHeight(int points) {
        return points * 6 / 5 * 2;
    }

    String spec() { return mode() + "@" + scale; }

    /**
     * The display ikernel.args asks for (its last --phone-display), else this one; null for the
     * standard one, and for one that only follows the screen's shape where ikernel.args gives
     * its own --panel (which ikernel would otherwise replace with this).
     */
    PhoneDisplay effective(java.util.List<String> args) {
        int i = args.lastIndexOf("--phone-display");
        if (i < 0) return standard() || (args.contains("--panel") && points == 390 && scale == 3) ? null : this;
        PhoneDisplay asked = i + 1 < args.size() ? parse(args.get(i + 1)) : null;
        if (asked == null) throw new IllegalArgumentException("Invalid --phone-display");
        return asked;
    }

    /**
     * A spec exactly as spec() writes it, WxH@SCALE (no signs, spaces or leading zeros), if it
     * is one ikernel takes; null otherwise. identity.cpp's configure_display takes the same.
     */
    static PhoneDisplay parse(String spec) {
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("([1-9]\\d{0,4})x([1-9]\\d{0,4})@([23])").matcher(spec);
        if (!m.matches()) return null;
        int w = Integer.parseInt(m.group(1)), h = Integer.parseInt(m.group(2)), s = Integer.parseInt(m.group(3));
        if (w % s != 0 || h % s != 0) return null;
        int points = w / s, hp = h / s;
        boolean offered = false;
        for (int p : WIDTHS) if (p == points) offered = true;
        if (!offered || hp % 2 != 0 || hp < stockHeight(points) || hp > maxHeight(points)) return null;
        return new PhoneDisplay(points, s, hp);
    }

    boolean standard() { return points == 390 && scale == 3 && heightPoints == stockHeight(390); }
    String mode() { return width + "x" + height; }
}
