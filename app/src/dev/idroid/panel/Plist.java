// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.util.Log;
import android.util.Xml;

import org.xmlpull.v1.XmlPullParser;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * A property list read as a dictionary: a container's metadata, or an app's Info.plist.
 *
 * iOS writes both ways - the firmware's own as a binary plist ("bplist00"), the ones this app
 * writes as XML - and both are read here, because these two files are what decides which apps
 * the Files app lists and what each one is called.
 */
final class Plist {
    private static final String TAG = "iDroid";

    private Plist() { }

    /** The top-level dictionary of the plist at f, or null where it cannot be read. */
    static Map<String, Object> dictionary(File f) {
        byte[] bytes = read(f);
        if (bytes == null) return null;
        Object value;
        try {
            value = binary(bytes) ? fromBinary(bytes) : fromXml(bytes);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "cannot read plist " + f, e);
            return null;
        }
        if (!(value instanceof Map)) return null;
        @SuppressWarnings("unchecked") Map<String, Object> dict = (Map<String, Object>) value;
        return dict;
    }

    /** A string value of a dictionary, or null when it is absent or empty. */
    static String string(Map<String, Object> dict, String key) {
        if (dict == null) return null;
        Object value = dict.get(key);
        return value instanceof String && !((String) value).isEmpty() ? (String) value : null;
    }

    /** Whether a dictionary's key is true. An integer counts, as CoreFoundation reads one. */
    static boolean bool(Map<String, Object> dict, String key) {
        if (dict == null) return false;
        Object value = dict.get(key);
        if (value instanceof Boolean) return (Boolean) value;
        return value instanceof Number && ((Number) value).longValue() != 0;
    }

    /** The dictionaries of an array value, in order. */
    static List<Map<String, Object>> dictionaries(Map<String, Object> dict, String key) {
        List<Map<String, Object>> out = new ArrayList<>();
        if (dict == null) return out;
        Object value = dict.get(key);
        if (!(value instanceof List)) return out;
        for (Object item : (List<?>) value) {
            if (!(item instanceof Map)) continue;
            @SuppressWarnings("unchecked") Map<String, Object> one = (Map<String, Object>) item;
            out.add(one);
        }
        return out;
    }

    private static byte[] read(File f) {
        if (!f.isFile() || f.length() <= 0 || f.length() > (1 << 22)) return null;
        byte[] bytes = new byte[(int) f.length()];
        try (InputStream in = new FileInputStream(f)) {
            int n = 0;
            while (n < bytes.length) {
                int r = in.read(bytes, n, bytes.length - n);
                if (r < 0) break;
                n += r;
            }
            return n == bytes.length ? bytes : null;
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + f, e);
            return null;
        }
    }

    // ---- XML ---------------------------------------------------------------------------

    private static Object fromXml(byte[] bytes) throws IOException {
        try {
            XmlPullParser p = Xml.newPullParser();
            p.setInput(new ByteArrayInputStream(bytes), "UTF-8");
            for (int e = p.next(); e != XmlPullParser.END_DOCUMENT; e = p.next()) {
                if (e == XmlPullParser.START_TAG && !"plist".equals(p.getName())) return xmlValue(p);
            }
            return null;
        } catch (IOException e) {
            throw e;
        } catch (Exception e) {
            throw new IOException("not a plist: " + e, e);
        }
    }

    /** The value whose start tag the parser is at; ends after that value's end tag. */
    private static Object xmlValue(XmlPullParser p) throws Exception {
        String tag = p.getName();
        if ("dict".equals(tag)) {
            Map<String, Object> dict = new LinkedHashMap<>();
            while (true) {
                int e = p.next();
                if (e == XmlPullParser.END_DOCUMENT || e == XmlPullParser.END_TAG) return dict;
                if (e != XmlPullParser.START_TAG || !"key".equals(p.getName())) continue;
                String key = p.nextText();
                while (p.getEventType() != XmlPullParser.START_TAG) {
                    if (p.next() == XmlPullParser.END_DOCUMENT) return dict;
                }
                dict.put(key, xmlValue(p));
            }
        }
        if ("array".equals(tag)) {
            List<Object> array = new ArrayList<>();
            while (true) {
                int e = p.next();
                if (e == XmlPullParser.END_DOCUMENT || e == XmlPullParser.END_TAG) return array;
                if (e == XmlPullParser.START_TAG) array.add(xmlValue(p));
            }
        }
        if ("true".equals(tag) || "false".equals(tag)) {
            boolean value = "true".equals(tag);
            skip(p);
            return value;
        }
        if ("integer".equals(tag)) {
            String text = p.nextText().trim();
            try {
                return text.startsWith("0x") ? Long.valueOf(Long.parseLong(text.substring(2), 16)) : Long.valueOf(text);
            } catch (NumberFormatException e) {
                return null;
            }
        }
        if ("real".equals(tag)) {
            try {
                return Double.valueOf(p.nextText().trim());
            } catch (NumberFormatException e) {
                return null;
            }
        }
        if ("string".equals(tag)) return p.nextText();
        skip(p);  // <data>, <date> and anything else: not read here
        return null;
    }

    private static void skip(XmlPullParser p) throws Exception {
        int depth = 1;
        while (depth > 0) {
            int e = p.next();
            if (e == XmlPullParser.END_DOCUMENT) return;
            if (e == XmlPullParser.START_TAG) ++depth;
            else if (e == XmlPullParser.END_TAG) --depth;
        }
    }

    // ---- binary ------------------------------------------------------------------------

    private static boolean binary(byte[] b) {
        return b.length > 8 && b[0] == 'b' && b[1] == 'p' && b[2] == 'l' && b[3] == 'i'
                && b[4] == 's' && b[5] == 't' && b[6] == '0' && b[7] == '0';
    }

    /** The object table of a "bplist00": a 32-byte trailer says where everything is. */
    private static Object fromBinary(byte[] b) {
        if (b.length < 40) return null;
        int t = b.length - 32;
        int offsetSize = b[t + 6] & 0xFF, refSize = b[t + 7] & 0xFF;
        if (offsetSize < 1 || offsetSize > 8 || refSize < 1 || refSize > 8) return null;
        long objects = be(b, t + 8, 8), top = be(b, t + 16, 8), table = be(b, t + 24, 8);
        if (objects <= 0 || top < 0 || top >= objects || table < 0 || table >= b.length) return null;
        return object(b, table, offsetSize, refSize, objects, (int) top, 0);
    }

    private static Object object(byte[] b, long table, int offsetSize, int refSize, long count,
                                 int ref, int depth) {
        if (depth > 64 || ref < 0 || ref >= count) return null;
        int at = (int) be(b, table + (long) ref * offsetSize, offsetSize);
        if (at < 0 || at >= b.length) return null;
        int marker = b[at] & 0xFF, kind = marker >> 4, info = marker & 0xF;
        int p = at + 1;
        if (kind == 0x0) return info == 0x9 ? Boolean.TRUE : info == 0x8 ? Boolean.FALSE : null;
        if (kind == 0x1) return be(b, p, 1 << info);
        if (kind == 0x2) {
            int n = 1 << info;
            long bits = be(b, p, n);
            return n == 4 ? (Object) (double) Float.intBitsToFloat((int) bits)
                    : (Object) Double.longBitsToDouble(bits);
        }
        if (kind == 0x3) return null;  // a date: not read here
        if (kind == 0x4 || kind == 0x5 || kind == 0x6) {
            int[] size = {info, p};
            if (info == 0xF && !length(b, size)) return null;
            long n = size[0];
            p = size[1];
            // A UTF-16 string's length counts characters, not bytes: two bytes each.
            long bytes = kind == 0x6 ? n * 2 : n;
            if (n < 0 || bytes < 0 || p + bytes > b.length) return null;
            if (kind == 0x5) return new String(b, p, (int) n, StandardCharsets.ISO_8859_1);
            if (kind == 0x6) return new String(b, p, (int) bytes, StandardCharsets.UTF_16BE);
            return null;  // data: not read here
        }
        if (kind == 0x8) return be(b, p, info + 1);  // a UID, which is an integer
        if (kind == 0xA || kind == 0xD) {
            int[] size = {info, p};
            if (info == 0xF && !length(b, size)) return null;
            long n = size[0];
            p = size[1];
            if (n < 0 || n > (1 << 20) || p + n * refSize > b.length) return null;
            if (kind == 0xA) {
                List<Object> array = new ArrayList<>();
                for (int k = 0; k < n; ++k) {
                    array.add(object(b, table, offsetSize, refSize, count,
                            (int) be(b, p + (long) k * refSize, refSize), depth + 1));
                }
                return array;
            }
            if (p + n * 2 * refSize > b.length) return null;
            Map<String, Object> dict = new LinkedHashMap<>();
            for (int k = 0; k < n; ++k) {
                Object key = object(b, table, offsetSize, refSize, count,
                        (int) be(b, p + (long) k * refSize, refSize), depth + 1);
                Object value = object(b, table, offsetSize, refSize, count,
                        (int) be(b, p + (long) (n + k) * refSize, refSize), depth + 1);
                if (key instanceof String) dict.put((String) key, value);
            }
            return dict;
        }
        return null;
    }

    /** The length an object holds when its nibble is 0xF: an integer object follows it. */
    private static boolean length(byte[] b, int[] size) {
        int p = size[1];
        if (p >= b.length) return false;
        int n = 1 << (b[p] & 0xF);
        long value = be(b, p + 1, n);
        if (value < 0 || value > Integer.MAX_VALUE) return false;
        size[0] = (int) value;
        size[1] = p + 1 + n;
        return true;
    }

    /** An unsigned big-endian integer of n bytes; -1 where it does not fit. */
    private static long be(byte[] b, long where, int n) {
        if (n < 1 || n > 8 || where < 0 || where + n > b.length) return -1;
        int at = (int) where;
        long value = 0;
        for (int k = 0; k < n; ++k) value = (value << 8) | (b[at + k] & 0xFFL);
        return value < 0 ? -1 : value;
    }
}
