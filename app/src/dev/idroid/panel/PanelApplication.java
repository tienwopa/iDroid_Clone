// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Application;

/**
 * The process's own context, in the language the settings name.
 *
 * An activity wraps its base context (LangSwitch), but anything that takes
 * getApplicationContext() - the installer's status lines, the update offer, the boot's reports -
 * gets this object instead, and would otherwise be in the phone's language. Wrapping here makes
 * the application context carry the choice too.
 *
 * A language chosen while the process runs is in the activities at once (they are made again);
 * this object's configuration is the one the process started with, so a string that must follow
 * the choice at the moment it is made asks for LangSwitch.app() instead.
 */
public final class PanelApplication extends Application {
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(LangSwitch.wrap(base));
    }
}
