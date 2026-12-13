// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.List;

/**
 * The settings' one debugging switch: ikernel's trap log.
 *
 * A defect in the guest - a file call answered wrongly, a program that cannot do what it
 * should - is visible only with ikernel's own record of the calls it answered, and that
 * record is a command-line option (`--log trap`). Asking a user to type it into a file
 * under the app's data directory is asking them to have a computer to hand: this turns it
 * into a switch, and the next boot writes the option.
 *
 * What is in it, and what is not, is decided here, without Android's types, so that it can
 * be tested on a host: the option means the same at every boot, and a mask chosen by hand in
 * `ikernel.args` is not overridden.
 */
final class KernelLog {
    /** The preference (the settings' "panel" file) the switch keeps its state in. */
    static final String KEY = "kernel_log";

    /** The option the switch adds, and what it turns on. */
    private static final String OPTION = "--log";

    /**
     * The scopes the settings offer. "trap" is every call, and as much detail as ikernel has;
     * "fs" is the calls that name a file or a directory, with the names in them and their
     * result. A boot of iOS writes the first at six to eight megabytes a second and the second
     * at about a hundredth of that, which is the difference between two seconds of a boot and
     * a whole session: a fault the user has to reproduce is only in the log if the log is
     * still being written when they do.
     */
    static final String KEY_SCOPE = "kernel_log_scope";

    static final String SCOPE_ALL = "trap";

    static final String SCOPE_FILES = "fs";

    /**
     * A stored scope, or the one the switch means by itself: the file calls. That is the
     * default because it is the one that is still being written when the user reaches the
     * fault - the detailed mask has ten seconds of a boot in it. A value from another version
     * reads as the default rather than as nothing.
     */
    static String scope(String stored) {
        return SCOPE_ALL.equals(stored) ? SCOPE_ALL : SCOPE_FILES;
    }

    /**
     * What to add to a boot's command line: the option and its mask when the switch is on and
     * `ikernel.args` does not already choose a mask, and nothing otherwise. A mask there was
     * asked for by hand, which is the user being more specific than a switch can be.
     */
    static String[] forBoot(boolean on, List<String> args, String scope) {
        if (!on || givenByHand(args)) return new String[0];
        return new String[] {OPTION, scope(scope)};
    }

    /**
     * Whether `ikernel.args` already passes the option. Only the option counts, not its mask:
     * a guest program that happens to be started with an argument spelled `trap` says nothing
     * about the kernel's log, and reading it as a mask would quietly turn the switch off.
     */
    static boolean givenByHand(List<String> args) {
        if (args == null) return false;
        for (String a : args) if (a != null && OPTION.equals(a.trim())) return true;
        return false;
    }
}
