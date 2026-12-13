// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.util.List;

/**
 * What a transfer decides about names and places, with nothing of Android's in it.
 *
 * These are the parts of sending and receiving files that can be wrong without a device to
 * see it on: the name a copied file gets and the one it is held under while its bytes
 * arrive, the id a picked folder's Uri carries, and whether there is anywhere to copy into
 * at all. Kept here, they are one owner each - the picker and "Copy all" ask the same
 * question - and they are tested on a host (tests/host/TransferNamesTest.java).
 */
final class TransferNames {
    /**
     * A display name as a file name here: never empty, never a path, never hidden. iOS's own
     * listings leave a name beginning with a dot out, so a hidden file of Android's would
     * arrive unseen.
     */
    static String safe(String name) { return safe(name, "file"); }

    /** As above, for a folder: the name a nameless or hidden one takes instead. */
    static String safe(String name, String fallback) {
        String s = name == null ? "" : name.trim().replace('/', '_');
        return s.isEmpty() || s.startsWith(".") ? fallback : s;
    }

    /**
     * A new file of that name in the directory, made here and empty, so that no other copy
     * arriving at the same time can take the name too: the making is what takes it, not a
     * look followed by a later rename. The caller fills it and renames onto a name of its
     * own choosing only if it must.
     */
    static File reserve(File dir, String name) throws IOException {
        String clean = safe(name);
        for (int i = 1; i < kTries; ++i) {
            File candidate = new File(dir, candidate(clean, i));
            if (candidate.createNewFile()) return candidate;
        }
        File last = new File(dir, stamped(clean));
        if (last.createNewFile()) return last;
        throw new IOException("cannot make a file in " + dir);
    }

    /**
     * A new directory of that name in the directory, for an imported folder. Made, not
     * looked up: two folders of a picked tree whose names only look alike after being made
     * into file names ("a/b" and "a_b") get one directory each, instead of the second one's
     * files landing in the first's.
     */
    static File mkdir(File dir, String name) throws IOException {
        String clean = safe(name, "folder");
        for (int i = 1; i < kTries; ++i) {
            File candidate = new File(dir, candidate(clean, i));
            if (candidate.mkdir()) return candidate;
        }
        File last = new File(dir, stamped(clean));
        if (last.mkdir()) return last;
        throw new IOException("cannot make a directory in " + dir);
    }

    /** How many numbered names are tried before one stamped with the clock is tried instead. */
    private static final int kTries = 1000;

    /**
     * The i-th name a new entry is tried under: `name`, then `base 2.ext`, `base 3.ext`, ...
     * Made when it is tried, so an import of a thousand files that never collides builds
     * none of the names it never reaches.
     */
    private static String candidate(String clean, int i) {
        if (i == 1) return clean;  // the name itself, which is the one that usually wins
        int dot = clean.lastIndexOf('.');
        String base = dot > 0 ? clean.substring(0, dot) : clean;
        return base + " " + i + (dot > 0 ? clean.substring(dot) : "");
    }

    /** A name of its own once every numbered one is taken: the clock is the part that differs. */
    private static String stamped(String clean) {
        int dot = clean.lastIndexOf('.');
        String base = dot > 0 ? clean.substring(0, dot) : clean;
        return base + " " + System.currentTimeMillis() + (dot > 0 ? clean.substring(dot) : "");
    }

    /**
     * A folder below Downloads/iDroid, given the one it is in (null at the top) and its own
     * name: what an export keeps of the tree it copies, so that two folders holding a file
     * of one name give two files. A name made a file name first, as a file's is.
     */
    static String under(String into, String name) {
        String clean = safe(name, "folder");
        return into == null || into.isEmpty() ? clean : into + "/" + clean;
    }

    /**
     * A folder's name for an export, made free among the names already taken at its level:
     * two names of the tree can become one file name ("a/b" and "a_b" both do), and a copy
     * that merged them would lose the tree the export is meant to keep. The names taken are
     * added here, lowercased, because a file system that ignores case would merge them too.
     */
    static String uniqueIn(java.util.Set<String> taken, String name) {
        String clean = safe(name, "folder");
        String free = clean;
        for (int i = 2; !taken.add(free.toLowerCase(java.util.Locale.ROOT)); ++i)
            free = clean + " " + i;
        return free;
    }

    /**
     * Whether an entry the list shows is something an export can read: a folder, or a file
     * with bytes in it. A named pipe or a socket has none, and a read of one never returns
     * - the guest installer's FIFO is such an entry - so a folder's copy leaves it out
     * rather than stopping there. The bits are stat(2)'s own (0170000 the file type,
     * 0040000 a folder, 0100000 a regular file), so this stays free of Android's types.
     */
    static boolean mayCopy(int mode) {
        int kind = mode & 0170000;
        return kind == 0100000 || kind == 0040000;
    }

    /**
     * A file of its own in the directory, for bytes still arriving. Android makes the name,
     * so two copies of one name at once never share it, and the dot at its front keeps it
     * out of what the list shows.
     */
    static File part(File dir) throws IOException {
        return File.createTempFile(".import-", ".part", dir);
    }

    /**
     * Whether a picked Uri names the tree itself - content://authority/tree/ID - rather than
     * one document of it - content://authority/tree/ID/document/ID2. The two carry their id
     * in different places, and DocumentsContract.getDocumentId refuses the first, which is
     * what made every folder import fail before it copied anything.
     */
    static boolean treeRoot(List<String> pathSegments) {
        return pathSegments.size() == 2 && "tree".equals(pathSegments.get(0));
    }

    /**
     * Whether a copy into the folder shown may start. At the top with no "On My iPhone" the
     * list shows the firmware root only because there is no Files container to open; a copy
     * sent there is somewhere iOS shows nothing. A place the user went to themselves is not
     * that: the picker's destination is one they asked for, whatever it is.
     */
    static boolean maySendInto(boolean atTop, boolean missingFiles, boolean chosen) {
        return !(atTop && missingFiles && !chosen);
    }
}
