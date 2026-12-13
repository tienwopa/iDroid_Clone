// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Locale;

/**
 * The language the app's own screens are in.
 *
 * Android has kept a language per app since Android 13 (LocaleManager), but this app is built
 * without a library that would reach it on the versions before that, and it runs on phones of
 * every version from 8. The choice is a preference here, and each screen is made in a context
 * whose configuration carries it: the same rule on every version, and one place - this one -
 * that says which languages are offered and what a stored value means.
 *
 * Nothing of Android's is in it, so it is tested on a host (tests/host/LangTest.java).
 */
final class Lang {
    /** The preference (the settings' "panel" file) the choice is kept in. */
    static final String KEY = "language";

    /** Follow the phone's own language: what the app did before there was a choice. */
    static final String SYSTEM = "system";

    /** The languages the app has strings for (app/res/values, app/res/values-zh). */
    static final String[] TAGS = {"en", "zh"};

    /** The tag a stored value names, or null for the phone's own language. */
    static String tagOf(String stored) {
        if (stored == null) return null;
        for (String tag : TAGS) if (tag.equals(stored)) return tag;
        return null;
    }

    /** The locale of a stored value, or null for the phone's own language. */
    static Locale localeOf(String stored) {
        String tag = tagOf(stored);
        return tag == null ? null : Locale.forLanguageTag(tag);
    }

    /**
     * Whether the app's text is Chinese: the choice when there is one, the phone's language
     * otherwise. A release's notes are written in both, and which half is shown is this - not
     * the phone's language, which is what it was before there was a choice.
     */
    static boolean isChinese(String stored, String phoneLanguage) {
        String tag = tagOf(stored);
        return tag != null ? tag.equals("zh") : "zh".equals(phoneLanguage);
    }

    /**
     * The label of the language a stored value names, and the one the settings put first: a
     * language is named in itself, so that it is found by someone who cannot read the screen
     * it is on. A value the app has no strings for is the phone's own.
     */
    static String label(String stored, String system) {
        String tag = tagOf(stored);
        if (tag == null) return system;
        return tag.equals("zh") ? "简体中文" : "English";
    }
}
