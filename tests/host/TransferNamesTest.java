// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Collections;

/** The decisions TransferNames makes about names and places: scripts/test-host.sh, CI. */
public final class TransferNamesTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    public static void main(String[] args) throws Exception {
        // A display name as a file name: never empty, never a path, never hidden.
        check(TransferNames.safe("holiday.jpg").equals("holiday.jpg"));
        check(TransferNames.safe("a/b.txt").equals("a_b.txt"));
        check(TransferNames.safe("  notes.txt  ").equals("notes.txt"));
        check(TransferNames.safe("").equals("file"));
        check(TransferNames.safe(null).equals("file"));
        check(TransferNames.safe(".nomedia").equals("file"));
        check(TransferNames.safe("  .nomedia").equals("file"));
        check(TransferNames.safe("Photos", "folder").equals("Photos"));
        check(TransferNames.safe(".Photos", "folder").equals("folder"));

        File dir = Files.createTempDirectory("transfer-names-test").toFile();

        // A name is taken by making the file: a name taken already gets the next one, and
        // an earlier transfer is never overwritten.
        File one = TransferNames.reserve(dir, "a.txt");
        check(one.equals(new File(dir, "a.txt")) && one.isFile());
        Files.write(one.toPath(), "one".getBytes(StandardCharsets.UTF_8));
        File two = TransferNames.reserve(dir, "a.txt");
        check(two.equals(new File(dir, "a 2.txt")) && two.isFile());
        File three = TransferNames.reserve(dir, "a.txt");
        check(three.equals(new File(dir, "a 3.txt")));
        File noext = TransferNames.reserve(dir, "noext");
        check(noext.equals(new File(dir, "noext")));
        check(TransferNames.reserve(dir, "noext").equals(new File(dir, "noext 2")));
        // Two at once cannot take the same name: the making refuses the second.
        check(!TransferNames.reserve(dir, "weekend.mov").equals(TransferNames.reserve(dir, "weekend.mov")));

        // An imported folder gets one of its own: two names that only look alike once they
        // are file names do not land in one directory.
        File a = TransferNames.mkdir(dir, "a/b");
        File b = TransferNames.mkdir(dir, "a_b");
        check(a.isDirectory() && b.isDirectory());
        check(!a.equals(b));
        check(b.equals(new File(dir, "a_b 2")));
        check(TransferNames.mkdir(dir, "a_b").equals(new File(dir, "a_b 3")));

        // Two copies of one name at once do not share a temporary file.
        File part1 = TransferNames.part(dir), part2 = TransferNames.part(dir);
        check(!part1.equals(part2));
        check(part1.isFile() && part2.isFile());
        check(part1.getName().startsWith(".") && part1.getName().endsWith(".part"));

        // A folder's copy reads regular files and folders: a pipe, a socket or a device has
        // no bytes in it, and reading one (the installer's FIFO) would never return.
        check(TransferNames.mayCopy(0100000));   // a regular file
        check(TransferNames.mayCopy(0040000));   // a folder
        check(!TransferNames.mayCopy(0010000));  // a FIFO
        check(!TransferNames.mayCopy(0140000));  // a socket
        check(!TransferNames.mayCopy(0020000));  // a character device
        check(!TransferNames.mayCopy(0));        // could not be asked at all

        // An export keeps the tree: a folder below Downloads/iDroid is named by the folder it
        // is in, so two folders holding a file of one name give two files there.
        check("a".equals(TransferNames.under(null, "a")));       // a folder at the top
        check("a/b".equals(TransferNames.under("a", "b")));       // a folder below one
        check("b".equals(TransferNames.under("", "b")));          // an empty folder above is the top
        check("a/b_c".equals(TransferNames.under("a", "b/c")));   // a name made a file name first

        // Two names of the tree can become one file name ("a/b" and "a_b" both do), so the
        // names taken at a level are kept and a later one is given a free one.
        java.util.Set<String> taken = new java.util.HashSet<>();
        check("a_b".equals(TransferNames.uniqueIn(taken, "a/b")));   // first one keeps the name
        check("a_b 2".equals(TransferNames.uniqueIn(taken, "a_b"))); // the second is told apart
        check("a_b 3".equals(TransferNames.uniqueIn(taken, "a_b"))); // and so is the third
        check("c".equals(TransferNames.uniqueIn(taken, "c")));       // an unused name is not touched

        // The picker's answer names the tree itself; the folders below it name documents.
        check(TransferNames.treeRoot(Arrays.asList("tree", "primary:Documents")));
        check(!TransferNames.treeRoot(Arrays.asList("tree", "primary:Documents", "document", "primary:Documents/a")));
        check(!TransferNames.treeRoot(Collections.emptyList()));
        check(!TransferNames.treeRoot(Arrays.asList("document", "1")));

        // At a top that has no "On My iPhone", nothing is copied into the firmware root -
        // unless that is where the user went themselves.
        check(!TransferNames.maySendInto(true, true, false));
        check(TransferNames.maySendInto(true, true, true));
        check(TransferNames.maySendInto(true, false, false));
        check(TransferNames.maySendInto(false, true, false));

        File[] made = dir.listFiles();
        if (made != null) for (File f : made) {
            File[] inner = f.isDirectory() ? f.listFiles() : null;
            if (inner != null) for (File g : inner) check(g.delete());
            check(f.delete());
        }
        check(dir.delete());
        System.out.println("TransferNamesTest: all ok");
    }
}
