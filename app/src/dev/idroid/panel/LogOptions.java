// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * What a shared archive of the logs keeps: how much of each log, and which of its lines.
 *
 * The default was "the last 16 MB", which sounds generous and is not. Measured on a vivo
 * X300 Pro with the trap log on, ikernel writes six to eight MB a second - a boot filled
 * 335 MB in 54 seconds - so 16 MB is seconds of a boot; and of those lines, 49.5% are
 * `kevent`/`workq` continuations and 19.1% other kernel events, while the file calls a report
 * is about are 1.0% of them. A user who reproduced a fault and shared the logs got seconds of
 * a boot and no file call at all - which is why the fault was never in the archive.
 *
 * So the size is a choice, and so is what a line has to be to be kept. Nothing of Android's
 * is here, so it is tested on a host (tests/host/LogOptionsTest.java).
 */
final class LogOptions {
    static final String KEY_TAIL = "log_tail_mb";
    static final String KEY_FILTER = "log_filter";
    static final String KEY_ERRORS = "log_errors_only";

    /** The sizes the settings offer, in megabytes; 0 is the whole log. */
    static final int[] TAILS = {16, 64, 256, 0};

    /**
     * The default: 64 MB of a log written only with the file calls, which on a phone is about
     * twenty minutes of using the system - long enough to reproduce a fault and open the
     * settings. (Of the trap log it would be ten seconds; the two defaults belong together.)
     */
    static final int DEFAULT_TAIL = 64;

    /** A stored size made a size the settings offer: an unknown one is the default. */
    static int tailMb(String stored) {
        try {
            int mb = Integer.parseInt(stored == null ? "" : stored.trim());
            for (int choice : TAILS) if (choice == mb) return mb;
        } catch (NumberFormatException ignored) {
            // (not a number: the default)
        }
        return DEFAULT_TAIL;
    }

    /** A size in bytes; 0 (the whole log) is everything a File can be. */
    static long tailBytes(int mb) {
        return mb <= 0 ? Long.MAX_VALUE : mb * (1L << 20);
    }

    /**
     * The words a line has to contain to be kept, from what the user typed: separated by
     * commas or spaces, empty ones dropped. Empty means every line.
     */
    static String[] words(String stored) {
        if (stored == null) return new String[0];
        java.util.List<String> out = new java.util.ArrayList<>();
        for (String w : stored.split("[, \t]+")) {
            String t = w.trim();
            if (!t.isEmpty()) out.add(t.toLowerCase(java.util.Locale.ROOT));
        }
        return out.toArray(new String[0]);
    }

    /**
     * Whether a line of the log is kept. The rules narrow together: with both on, a line is
     * kept only when it is an error *and* holds one of the words. Every line is kept when no
     * rule is on - which is the archive of a fault nobody knows the shape of yet.
     *
     * "Only errors" keeps the lines that say something went wrong: the answer of a call that
     * failed (`errno N`), the kernel's own notes (`ikernel:`), and the words the preparation
     * tools and Android's own programs use for a failure. A log whose setup half failed is a
     * log about a fault, and those lines are not all `errno`.
     */
    static boolean keep(String line, String[] words, boolean errorsOnly) {
        if (line == null) return false;
        if (words.length == 0 && !errorsOnly) return true;
        String lower = line.toLowerCase(java.util.Locale.ROOT);
        if (errorsOnly && !isError(line)) return false;
        if (words.length == 0) return true;
        for (String w : words) if (lower.contains(w)) return true;
        return false;
    }

    /**
     * Whether a line of a log says that something went wrong. What the call was given is not
     * read: a file called error.log, and a write whose first bytes spell "failed", are the
     * guest's own text and say nothing about the call. Only its name and its answer are.
     */
    static boolean isError(String line) {
        String said = withoutArgs(line.toLowerCase(java.util.Locale.ROOT));
        if (said.startsWith("ikernel:")) return true;   // the kernel's notes: a cut log, a refusal
        if (said.contains("errno ")) return true;       // the answer of a call that failed
        for (String bad : ERROR_WORDS) if (said.contains(bad)) return true;
        return false;
    }

    /** A line with what the call was given cut out: "name(args) = answer" -> "name = answer". */
    private static String withoutArgs(String lower) {
        int open = lower.indexOf('(');
        int close = lower.lastIndexOf(')');
        if (open < 0 || close < open) return lower;
        return lower.substring(0, open) + lower.substring(close + 1);
    }

    /** How the tools that write these logs, and Android's own, say a thing did not happen. */
    private static final String[] ERROR_WORDS = {
        " failed", " failure", " cannot ", " can't ", " could not", " unable to", " refused",
        " denied", " error", "exception", "no such file", "not found",
    };

    /**
     * What an archive keeps, for the line it writes about itself and for the settings' last
     * row: the size, and what of it. English, because it is the archive's own metadata, read
     * by whoever the report goes to; a screen says the same thing out of its own resources
     * (SettingsActivity.logsSummary), in the language the screen is in.
     */
    static String describe(int mb, String[] words, boolean errorsOnly) {
        String size = mb <= 0 ? "the whole log" : mb + " MB";
        String rule = rule(words, errorsOnly);
        return rule.isEmpty() ? size : size + ", " + rule;
    }

    /** The rule alone, for the line an archive writes about what it kept. */
    static String rule(String[] words, boolean errorsOnly) {
        StringBuilder s = new StringBuilder();
        if (errorsOnly) s.append("errors only");
        if (words.length > 0) {
            if (errorsOnly) s.append(" and ");
            s.append("lines with ");
            for (int i = 0; i < words.length; ++i) s.append(i > 0 ? ", " : "").append(words[i]);
        }
        return s.toString();
    }
}
