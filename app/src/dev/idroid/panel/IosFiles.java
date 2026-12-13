// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Files between Android and iOS.
 *
 * There is no protocol here: iOS's root is a directory of this app's (files/root, the firmware
 * unpacked), so a file "in iOS" and a file "on Android" are two places one program can read and
 * write. What is left is to put each file where the other side looks:
 *
 * - Android to iOS: into the iOS directory the user chose, written as NAME.part and renamed when
 *   whole, so that no half file is ever seen there.
 * - iOS to Android: into Android's Downloads/iDroid (a MediaStore download), where every file
 *   manager and the Files app of Android's own picker see it.
 *
 * Owners: a file written here gets no owner attribute (this is Java, and the guest's owner lives
 * in an xattr only ikernel writes), so iOS reads it as owned by whoever the app's host user maps
 * to. It is made readable and writable for all (0666, 0777 for a directory) for that reason.
 */
final class IosFiles {
    private static final String TAG = "iDroid";

    private IosFiles() { }

    /** The iOS file system's root: the same tree the guest sees as "/". */
    static File root(Context c) {
        return new File(Kernel.home(c), "root");
    }

    /** The app group the Files app's local storage lives in ("On My iPhone"). */
    private static final String LOCAL_STORAGE_GROUP = "group.com.apple.FileProvider.LocalStorage";

    /**
     * The folder iOS's Files app shows as **On My iPhone**: `File Provider Storage` in the
     * app group `group.com.apple.FileProvider.LocalStorage`, under
     * `/private/var/mobile/Containers/Shared/AppGroup/<UUID>-<group>/`.
     *
     * The UUID is the container manager's, made when the group is first asked for, so it is not
     * a name that can be written down: it is read back from the metadata plist each container
     * carries (`.com.apple.mobile_container_manager.metadata.plist`, whose
     * `MCMMetadataIdentifier` is the group). The directory is not made here - a container
     * manager that finds one it did not make refuses it - and `null` means this Data volume
     * has no such container yet, which is what the app shows as "open Files once".
     */
    static File filesApp(Context c) {
        File groups = new File(root(c), "private/var/mobile/Containers/Shared/AppGroup");
        File[] containers = groups.listFiles();
        if (containers == null) return null;
        for (File container : containers) {
            File plist = new File(container, ".com.apple.mobile_container_manager.metadata.plist");
            if (isGroup(plist, LOCAL_STORAGE_GROUP)) return new File(container, "File Provider Storage");
        }
        return null;
    }

    /** The metadata plist every container carries, whose MCMMetadataIdentifier is its name. */
    private static final String METADATA = ".com.apple.mobile_container_manager.metadata.plist";

    /** One app's folder of "On My iPhone": the app container's own Documents directory. */
    static final class AppFolder {
        final String name;      // what the app calls itself, which is what Files shows
        final File documents;
        AppFolder(String name, File documents) { this.name = name; this.documents = documents; }
    }

    /**
     * The app folders "On My iPhone" shows beside the shared storage.
     *
     * An app's own Documents is in that app's data container, not in File Provider Storage, so
     * the shared storage has no entry for it; Files adds the folder of each app that opens its
     * documents in place, named as that app names itself. What decides it is the app's own
     * Info.plist, in its bundle container (/private/var/containers/Bundle/Application/<UUID>/
     * <name>.app): UIFileSharingEnabled or LSSupportsOpeningDocumentsInPlace is what Files reads
     * to list the folder at all. An app that sets neither, or whose bundle cannot be read, is
     * left out: listing every container would put folders there that iOS's Files has not.
     */
    static List<AppFolder> appFolders(Context c) {
        List<AppFolder> found = new ArrayList<>();
        File apps = new File(root(c), "private/var/mobile/Containers/Data/Application");
        File[] containers = apps.listFiles();
        if (containers == null) return found;
        Map<String, File> bundles = bundles(c);
        for (File container : containers) {
            File documents = new File(container, "Documents");
            if (!documents.isDirectory()) continue;
            String id = identifier(new File(container, METADATA));
            if (id == null) continue;
            File bundle = bundles.get(id);
            if (bundle == null) continue;
            Map<String, Object> info = Plist.dictionary(new File(bundle, "Info.plist"));
            if (!Plist.bool(info, "UIFileSharingEnabled")
                    && !Plist.bool(info, "LSSupportsOpeningDocumentsInPlace")) continue;
            // The app's own name, as Files shows it. A bundle that has none is left out rather
            // than shown by its identifier, which is not a name iOS ever puts there.
            String name = Plist.string(info, "CFBundleDisplayName");
            if (name == null) name = Plist.string(info, "CFBundleName");
            if (name == null) continue;
            found.add(new AppFolder(name, documents));
        }
        found.sort((x, y) -> x.name.compareToIgnoreCase(y.name));
        return found;
    }

    /** Every installed app's bundle by bundle id: /private/var/containers/Bundle/Application. */
    private static Map<String, File> bundles(Context c) {
        Map<String, File> byId = new HashMap<>();
        File[] containers = new File(root(c), "private/var/containers/Bundle/Application").listFiles();
        if (containers == null) return byId;
        for (File container : containers) {
            File[] items = container.listFiles();
            if (items == null) continue;
            for (File app : items) {
                if (!app.getName().endsWith(".app") || !app.isDirectory()) continue;
                String id = Plist.string(Plist.dictionary(new File(app, "Info.plist")), "CFBundleIdentifier");
                if (id != null) byId.put(id, app);
            }
        }
        return byId;
    }

    /**
     * The name a container's metadata plist gives it, or null.
     *
     * A container manager writes it as MCMMetadataIdentifier; the firmware's own plists are
     * binary and this app's are XML, and both are read. A plist whose key cannot be read is
     * left to the byte scan below, which finds the name by its shape.
     */
    private static String identifier(File plist) {
        String id = Plist.string(Plist.dictionary(plist), "MCMMetadataIdentifier");
        return id != null ? id : scanner(plist);
    }

    /**
     * The bundle id a plist names in its bytes, or null.
     *
     * The identifier is read as the first reverse-domain name in it that is not the container
     * manager's own - the app's, and the only one there of that shape.
     */
    private static String scanner(File plist) {
        if (!plist.isFile()) return null;
        byte[] bytes = new byte[(int) Math.min(plist.length(), 8192)];
        int n = 0;
        try (java.io.InputStream in = new java.io.FileInputStream(plist)) {
            while (n < bytes.length) {
                int r = in.read(bytes, n, bytes.length - n);
                if (r < 0) break;
                n += r;
            }
        } catch (java.io.IOException e) {
            Log.w(TAG, "cannot read " + plist, e);
            return null;
        }
        java.util.regex.Matcher m = java.util.regex.Pattern
                .compile("[A-Za-z][A-Za-z0-9-]*(?:\\.[A-Za-z0-9-]+){2,}")
                .matcher(new String(bytes, 0, n, java.nio.charset.StandardCharsets.ISO_8859_1));
        String apple = null;
        while (m.find()) {
            String s = m.group();
            if (s.startsWith("com.apple.mobile_container_manager")) continue;
            if (!s.startsWith("com.apple.")) return s;
            if (apple == null) apple = s;
        }
        return apple;
    }

    /**
     * Whether a container's metadata plist is the one of a group.
     *
     * The file is a few hundred bytes and holds `MCMMetadataIdentifier` and the group's name.
     * A device's own containers write it as a binary plist and ours as XML, but a plist keeps
     * its strings as they were written either way, so the group's name is in the bytes of both;
     * what this looks for is the key and the name together, out of the first 8 KB.
     */
    private static boolean isGroup(File plist, String group) {
        if (!plist.isFile()) return false;
        // The name is this container's and nothing else's: the whole value, not a substring
        // of the file (a group whose name extends this one is another group).
        return group.equals(Plist.string(Plist.dictionary(plist), "MCMMetadataIdentifier"));
    }

    /**
     * The host file a guest path names. The path is resolved through the links in the root (the
     * firmware's /var -> private/var) and refused where it would leave the root.
     */
    static File resolve(Context c, String guestPath) {
        File root = root(c);
        String path = guestPath == null || guestPath.isEmpty() ? "/" : guestPath;
        File f = new File(root, path.startsWith("/") ? path.substring(1) : path);
        try {
            String base = root.getCanonicalPath();
            String full = f.getCanonicalPath();
            if (!full.equals(base) && !full.startsWith(base + File.separator)) return null;
            return new File(full);
        } catch (IOException e) {
            return null;
        }
    }

    /** The guest path of a file of the root, or null where it is not one. */
    static String guestPath(Context c, File f) {
        try {
            String base = root(c).getCanonicalPath();
            String full = f.getCanonicalPath();
            if (full.equals(base)) return "/";
            if (!full.startsWith(base + File.separator)) return null;
            return full.substring(base.length());
        } catch (IOException e) {
            return null;
        }
    }

    /** The name a content provider gives a file, or null. */
    static String name(Context c, Uri u) {
        if ("file".equals(u.getScheme())) return u.getLastPathSegment();
        try (Cursor cur = c.getContentResolver().query(u, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cur != null && cur.moveToFirst() && !cur.isNull(0)) return cur.getString(0);
        } catch (RuntimeException e) {
            Log.w(TAG, "no name for " + u, e);
        }
        String last = u.getLastPathSegment();
        return last == null ? null : new File(last).getName();
    }

    /**
     * Copies what a content Uri names into the iOS directory, as NAME, and returns the file.
     * The bytes go to NAME.part first, which iOS's own listings never take for a file.
     */
    static File put(Context c, Uri u, File dir) throws IOException {
        return put(c, u, dir, name(c, u));
    }

    /** As above, under the name the caller knows it by (a picked folder's own listing). */
    static File put(Context c, Uri u, File dir, String name) throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot make " + dir);
        // The bytes arrive in a file of their own (TransferNames.part): Android makes its
        // name, so two copies of one name at once never share it, and its dot keeps it out
        // of what the list shows. The name the file will have is taken by making it
        // (TransferNames.reserve), so a copy that finishes at the same moment cannot take
        // the same one: an earlier transfer is never overwritten.
        File part = TransferNames.part(dir);
        File to = null;
        try {
            try (InputStream in = c.getContentResolver().openInputStream(u)) {
                if (in == null) throw new IOException("no stream for " + u);
                try (OutputStream out = new FileOutputStream(part)) {
                    byte[] buf = new byte[1 << 16];
                    for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            }
            to = TransferNames.reserve(dir, TransferNames.safe(name));
            if (!part.renameTo(to)) throw new IOException("cannot rename " + part);
        } catch (IOException | RuntimeException e) {
            part.delete();  // no half file, and no temporary one left behind
            if (to != null) to.delete();  // nor a name taken for a file that never arrived
            throw e;
        }
        to.setReadable(true, false);
        to.setWritable(true, false);
        return to;
    }

    /**
     * Copies an iOS file into Android's Downloads/iDroid under `into` (a folder below that,
     * or null for the top), returning the Uri it is at: a MediaStore download, which needs no
     * storage permission. (iDroid needs a 5.13 kernel, so the versions before Android 10 are
     * not ones it runs on.) The folder named is made by MediaStore as part of the insert.
     */
    static Uri pull(Context c, File f, String into, String name) throws IOException {
        if (Build.VERSION.SDK_INT < 29) throw new IOException("Android 10 or later");
        ContentValues v = new ContentValues();
        v.put(MediaStore.Downloads.DISPLAY_NAME, name != null ? name : f.getName());
        v.put(MediaStore.Downloads.MIME_TYPE, mime(f));
        v.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/iDroid"
                + (into == null || into.isEmpty() ? "" : "/" + into));
        // Pending until the bytes are all there: a copy this app is killed in the middle of
        // stays a pending item, which nothing lists and MediaStore collects, rather than half
        // a file with the name the user asked for. It is the same rule that keeps a copy
        // still arriving out of an export (`.part`), kept where Android can enforce it.
        v.put(MediaStore.Downloads.IS_PENDING, 1);
        ContentResolver cr = c.getContentResolver();
        Uri target = cr.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
        if (target == null) throw new IOException("MediaStore refused " + f.getName());
        try (InputStream in = new BufferedInputStream(new FileInputStream(f));
             OutputStream out = cr.openOutputStream(target)) {
            if (out == null) throw new IOException("no stream for " + target);
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            ContentValues done = new ContentValues();
            done.put(MediaStore.Downloads.IS_PENDING, 0);
            if (cr.update(target, done, null, null) != 1) throw new IOException("cannot publish " + target);
        } catch (IOException | RuntimeException e) {
            cr.delete(target, null, null);
            throw e;
        }
        return target;
    }

    private static String mime(File f) {
        String name = f.getName();
        int dot = name.lastIndexOf('.');
        String ext = dot < 0 ? "" : name.substring(dot + 1).toLowerCase(Locale.ROOT);
        switch (ext) {
            case "jpg": case "jpeg": return "image/jpeg";
            case "png": return "image/png";
            case "heic": return "image/heic";
            case "gif": return "image/gif";
            case "mp4": case "m4v": return "video/mp4";
            case "mov": return "video/quicktime";
            case "mp3": return "audio/mpeg";
            case "m4a": return "audio/mp4";
            case "pdf": return "application/pdf";
            case "txt": return "text/plain";
            case "zip": return "application/zip";
            default: return "application/octet-stream";
        }
    }
}
