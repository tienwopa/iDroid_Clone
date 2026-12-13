// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;

/** Host test of KernelLog: what the settings' debug switch adds to a boot's command line. */
public final class KernelLogTest {
    private static int failures;

    private static void check(boolean ok, String what) {
        if (!ok) {
            System.err.println("FAIL " + what);
            ++failures;
        }
    }

    public static void main(String[] args) {
        List<String> none = Collections.emptyList();

        // Off is off: a boot says what it always said.
        check(KernelLog.forBoot(false, none, KernelLog.SCOPE_ALL).length == 0, "off adds nothing");

        // On adds the option and its mask, in that order, as ikernel's own parser reads them.
        String[] on = KernelLog.forBoot(true, none, KernelLog.SCOPE_ALL);
        check(on.length == 2, "on adds two arguments");
        check("--log".equals(on[0]) && "trap".equals(on[1]), "on adds --log trap");

        // The scope the settings name is the mask; an unknown one is the detailed mask, so a
        // value from another version cannot make a boot log nothing.
        String[] files = KernelLog.forBoot(true, none, KernelLog.SCOPE_FILES);
        check(files.length == 2 && "fs".equals(files[1]), "the file scope is --log fs");
        check("fs".equals(KernelLog.scope("fs")) && "fs".equals(KernelLog.scope(null))
                && "fs".equals(KernelLog.scope("everything")), "the default and an unknown scope are the file calls");
        check("trap".equals(KernelLog.scope("trap")), "every call, when asked for");

        // The option chosen by hand in ikernel.args is not overridden by the switch.
        check(!KernelLog.givenByHand(none), "nothing given by hand");
        check(KernelLog.givenByHand(Arrays.asList("--log", "path")), "given by hand: --log path");
        check(KernelLog.givenByHand(Arrays.asList("  --log  ")), "given by hand, padded");
        check(!KernelLog.givenByHand(Arrays.asList("--panel-port", "1")), "another option is not the log");
        check(KernelLog.forBoot(true, Arrays.asList("--log", "path"), KernelLog.SCOPE_ALL).length == 0,
                "hand-chosen mask wins");
        check(KernelLog.forBoot(true, Arrays.asList("  --log  "), KernelLog.SCOPE_ALL).length == 0,
                "hand-chosen mask, padded");

        // Only the option counts: a guest program started with an argument spelled "trap" - or
        // any other option's value - says nothing about the kernel's log.
        check(!KernelLog.givenByHand(Arrays.asList("trap")), "a bare trap is not the option");
        check(!KernelLog.givenByHand(Arrays.asList("--guest-env", "trap")), "a value is not the option");
        check(KernelLog.forBoot(true, Arrays.asList("trap"), KernelLog.SCOPE_ALL).length == 2,
                "a bare trap does not turn it off");
        check(KernelLog.forBoot(true, Arrays.asList("--guest-env", "A=1"), KernelLog.SCOPE_ALL).length == 2,
                "other options do not count");

        if (failures != 0) {
            System.err.println("KernelLogTest: " + failures + " failed");
            System.exit(1);
        }
        System.out.println("KernelLogTest: all ok");
    }
}
