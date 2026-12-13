// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Host test of LogOptions: how much of a log an archive keeps, and which lines. */
public final class LogOptionsTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    public static void main(String[] args) {
        // A size is one the settings offer, or the default: a stored value from another
        // version cannot make an archive of 4 GB.
        check(LogOptions.tailMb(null) == 64);
        check(LogOptions.tailMb("") == 64);
        check(LogOptions.tailMb("64") == 64);
        check(LogOptions.tailMb(" 256 ") == 256);
        check(LogOptions.tailMb("0") == 0);            // the whole log
        check(LogOptions.tailMb("7") == 64);           // not offered: the default
        check(LogOptions.tailMb("999999") == 64);
        check(LogOptions.tailMb("many") == 64);
        check(LogOptions.tailMb("-1") == 64);
        check(LogOptions.tailBytes(16) == 16L << 20);
        check(LogOptions.tailBytes(0) == Long.MAX_VALUE);

        // Words are separated by commas or spaces, and compared in lower case: a user typing
        // "Open" means the same as "open".
        check(LogOptions.words(null).length == 0);
        check(LogOptions.words("   ").length == 0);
        String[] w = LogOptions.words(" open, unlink  ,ERRNO ");
        check(w.length == 3);
        check("open".equals(w[0]) && "unlink".equals(w[1]) && "errno".equals(w[2]));

        // No rule keeps everything; a rule keeps what it matches.
        String[] none = new String[0];
        check(LogOptions.keep("[42] gettimeofday(0, 0, 0, 0) = 0", none, false));
        check(!LogOptions.keep("[42] gettimeofday(0, 0, 0, 0) = 0", none, true));
        check(LogOptions.keep("[42] open(0x1, 0x2, 0, 0) = errno 0xd", none, true));
        check(LogOptions.keep("ikernel: the log was cut short", none, true));
        check(LogOptions.keep("[42] OPEN(0x1, 0x2, 0, 0) = 0", LogOptions.words("open"), false));
        check(!LogOptions.keep("[42] stat64(0x1, 0x2, 0, 0) = 0", LogOptions.words("open"), false));

        // The two rules narrow together: with both on, a line is kept only when it is an
        // error and holds one of the words.
        String[] words = LogOptions.words("unlink");
        check(!LogOptions.keep("[42] unlink(0x1, 0x2, 0, 0) = 0", words, true));          // not an error
        check(!LogOptions.keep("[42] open(0x1, 0x2, 0, 0) = errno 0x2", words, true));    // not the word
        check(LogOptions.keep("[42] unlink(0x1, 0x2, 0, 0) = errno 0xd", words, true));   // both
        check(!LogOptions.keep("[42] gettimeofday(0, 0, 0, 0) = 0", words, true));

        // An error is not only an errno: the kernel's notes, and what the tools that write
        // the other logs say when a step of theirs did not happen.
        check(LogOptions.keep("ikernel: pid 42 (x) truncates the kernel log: refused", none, true));
        check(LogOptions.keep("fwprep: failed to unpack the image", none, true));
        check(LogOptions.keep("AndroidRuntime: FATAL EXCEPTION: main", none, true));
        check(!LogOptions.keep("fwprep: unpacked the image", none, true));
        // What the call was given is the guest's own text: a file named error.log, or a write
        // whose first bytes spell "failed", says nothing about the call.
        check(!LogOptions.keep("[42] open(\"/Documents/error.log\", 0x0, 0, 0) = 0", none, true));
        check(!LogOptions.keep("[42] write(0x3, \"failed to start\", 0xf) = 0xf", none, true));
        check(LogOptions.keep("[42] open(\"/Documents/error.log\", 0x0, 0, 0) = errno 0x2", none, true));

        // What the settings say the archive keeps.
        check("16 MB".equals(LogOptions.describe(16, none, false)));
        check("64 MB".equals(LogOptions.describe(64, none, false)));
        check("the whole log".equals(LogOptions.describe(0, none, false)));
        check("64 MB, errors only".equals(LogOptions.describe(64, none, true)));
        check("64 MB, lines with open".equals(LogOptions.describe(64, LogOptions.words("open"), false)));
        check("64 MB, errors only and lines with open"
                .equals(LogOptions.describe(64, LogOptions.words("open"), true)));

        System.out.println("LogOptionsTest: all ok");
    }
}
