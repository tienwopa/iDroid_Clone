// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Host test of Lang: which languages the settings offer, and what a stored value means. */
public final class LangTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    public static void main(String[] args) {
        // The phone's own language is the default, and is what anything unknown means: a
        // stored value the app has no strings for must not leave a screen empty.
        check(Lang.tagOf(null) == null);
        check(Lang.tagOf(Lang.SYSTEM) == null);
        check(Lang.tagOf("") == null);
        check(Lang.tagOf("fr") == null);
        check(Lang.localeOf(Lang.SYSTEM) == null);

        // Each language the app has strings for is named by its own tag.
        check("en".equals(Lang.tagOf("en")));
        check("zh".equals(Lang.tagOf("zh")));
        check("en".equals(Lang.localeOf("en").toLanguageTag()));
        check("zh".equals(Lang.localeOf("zh").toLanguageTag()));

        // The label is the language's own name, so it can be found from a screen in a language
        // the reader does not know; the system choice is the screen's own word for it.
        check("English".equals(Lang.label("en", "Follow the phone")));
        check("简体中文".equals(Lang.label("zh", "Follow the phone")));
        check("Follow the phone".equals(Lang.label(Lang.SYSTEM, "Follow the phone")));
        check("Follow the phone".equals(Lang.label("fr", "Follow the phone")));

        // Which half of a release's notes is shown: the choice when there is one, the
        // phone's language otherwise - not the phone's language over the choice.
        check(Lang.isChinese("zh", "en"));
        check(!Lang.isChinese("en", "zh"));
        check(Lang.isChinese(Lang.SYSTEM, "zh"));
        check(!Lang.isChinese(Lang.SYSTEM, "en"));
        check(!Lang.isChinese(null, "en"));

        System.out.println("LangTest: all ok");
    }
}
