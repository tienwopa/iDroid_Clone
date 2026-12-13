// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.text.TextUtils;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * The files iOS has, from Android: one folder at a time, both directions of a copy, and the
 * actions a file manager has (open, copy across, delete).
 *
 * It opens at "My iPhone", the folder iOS's Files app shows first: that is the place a user
 * of either system starts from, and the one the two sides really share. The rest of the
 * firmware is one entry of the menu, at the paths iOS itself uses, so that a path seen in
 * either system names the same file in the other.
 *
 * A name can be found without walking the tree by hand (search, from the menu), and a path
 * can be typed (Go to path): the two ways into a firmware this deep that a finger alone does
 * not reach. Leaving the screen is the menu's, so that the back arrow can keep meaning "one
 * folder up" all the way to the top.
 *
 * There is no protocol between the two sides: iOS's root is this app's files/root, so a copy
 * is a write to it (IosFiles).
 */
public final class TransferActivity extends Activity {
    private static final String TAG = "TransferActivity";
    /** A selection of files, and a folder with what it holds: Android's two pickers. */
    private static final int PICK = 0x4653, PICK_FOLDER = 0x4654;

    /** The guest's root: the top of the firmware. */
    private static final String HOME = "/";

    /**
     * "My iPhone" is not a fixed path: it is `File Provider Storage` in the app group
     * `group.com.apple.FileProvider.LocalStorage`, whose container has a UUID the container
     * manager made (IosFiles.filesApp reads it back). The menu asks for it each time.
     */

    private static final int WHITE = 0xFFF5F5F7, GREY = 0xFF8E8E93, GREEN = 0xFF3DDC84;
    private static final int CARD = 0xFF1C1C1E, BG = 0xFF000000;

    /** Where the screen opens, and the top the back arrow stops at: "My iPhone". */
    private File top;
    private boolean topIsFilesApp;
    private File dir;
    /** The name of the folder shown, where it is not the folder's own ("On My iPhone" apps). */
    private String dirName;
    private boolean hidden;
    /** A search's words while its results are what the list shows, else null. */
    private String found;
    /** Where a copy that is being picked goes: the folder the picker was opened from. */
    private String target;
    /** No Files container yet: the screen says so rather than quietly showing the root. */
    private boolean missingFiles;
    /**
     * The user went somewhere themselves: the top is then a place they asked for, not the
     * one the screen falls back to when there is no Files container.
     */
    private boolean choseTop;
    /** Counts the searches, so that an older one's answers are dropped, not shown. */
    private int searchToken;
    /** The last search stopped at its limit: the list is not everything there is. */
    private boolean searchCut;
    private final List<Entry> shown = new ArrayList<>();

    /** One line of the list, and the words to show instead of the file's name and size. */
    private static final class Entry {
        final File file;
        final String name, note;
        Entry(File file, String name, String note) { this.file = file; this.name = name; this.note = note; }
    }

    private TextView title, crumb, empty;
    private BaseAdapter adapter;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        if (saved != null) hidden = saved.getBoolean("hidden", false);
        top = IosFiles.filesApp(this);
        topIsFilesApp = top != null && top.isDirectory();
        // No "My iPhone" to open at - the Data volume has no Files container yet - is said
        // in the list, not papered over by opening the firmware root: a copy sent there would
        // be somewhere iOS shows nothing.
        missingFiles = !topIsFilesApp;
        if (!topIsFilesApp) top = location(HOME);
        if (top == null) top = IosFiles.root(this);
        dir = top;
        // Back from a picker or a rotation: the folder that was open, not the top again.
        if (saved != null) {
            File again = saved.getString("dir") == null ? null : IosFiles.resolve(this, saved.getString("dir"));
            if (again != null && again.isDirectory()) dir = again;
            dirName = saved.getString("dirName");
            target = saved.getString("target");  // a picker that is still open answers here
            // The firmware root named in the menu is a place the user asked for: that it was
            // asked for has to survive the same replay as the folder it was asked in.
            choseTop = saved.getBoolean("choseTop", false);
        }

        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setBackgroundColor(BG);
        page.setFitsSystemWindows(true);

        page.addView(bar());

        ListView list = new ListView(this);
        list.setDivider(null);
        list.setDividerHeight(0);
        list.setBackgroundColor(BG);
        list.setPadding(dp(16), 0, dp(16), dp(8));
        list.setClipToPadding(false);
        adapter = new Adapter();
        list.setAdapter(adapter);
        list.setOnItemClickListener((parent, view, position, id) -> open(shown.get(position)));
        page.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        empty = new TextView(this);
        empty.setText(R.string.transfer_empty);
        empty.setTextSize(15);
        empty.setTextColor(GREY);
        empty.setGravity(Gravity.CENTER);
        empty.setPadding(0, dp(48), 0, 0);
        empty.setVisibility(View.GONE);
        page.addView(empty);

        page.addView(actions());
        setContentView(page);
        reload();
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean("hidden", hidden);
        out.putString("dir", IosFiles.guestPath(this, dir));
        out.putString("dirName", dirName);
        out.putString("target", target);
        out.putBoolean("choseTop", choseTop);
    }

    // ---- the frame -------------------------------------------------------------------

    /** The title bar: back, the folder's name, and the path it is at under it. */
    private View bar() {
        LinearLayout bar = new LinearLayout(this);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(8), dp(10), dp(8), dp(6));

        TextView back = new TextView(this);
        back.setText("\u2039");
        back.setTextSize(32);
        back.setTextColor(GREEN);
        back.setGravity(Gravity.CENTER);
        back.setPadding(dp(10), 0, dp(8), dp(2));
        back.setBackground(ripple(10));
        back.setOnClickListener(v -> up());
        bar.addView(back);

        LinearLayout texts = new LinearLayout(this);
        texts.setOrientation(LinearLayout.VERTICAL);
        title = new TextView(this);
        title.setTextSize(22);
        title.setTextColor(WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setSingleLine();
        title.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        crumb = new TextView(this);
        crumb.setTextSize(12);
        crumb.setTextColor(GREY);
        crumb.setSingleLine();
        crumb.setEllipsize(TextUtils.TruncateAt.START);
        texts.addView(title);
        texts.addView(crumb);
        bar.addView(texts, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView more = new TextView(this);
        more.setText("\u22ef");
        more.setTextSize(24);
        more.setTextColor(WHITE);
        more.setGravity(Gravity.CENTER);
        more.setPadding(dp(12), 0, dp(12), dp(6));
        more.setBackground(ripple(20));
        more.setOnClickListener(v -> menu());
        bar.addView(more);
        return bar;
    }

    /** The two copies: Android's files in, this folder's files out. */
    private View actions() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(dp(16), dp(8), dp(16), dp(16));
        row.addView(button(R.string.transfer_send, true, v -> pick(false)), new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams right = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        right.leftMargin = dp(10);
        row.addView(button(R.string.transfer_receive, false, v -> receiveAll()), right);
        return row;
    }

    private TextView button(int text, boolean primary, View.OnClickListener click) {
        TextView b = new TextView(this);
        b.setText(text);
        b.setTextSize(15);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(primary ? Color.BLACK : WHITE);
        b.setGravity(Gravity.CENTER);
        b.setPadding(dp(12), dp(13), dp(12), dp(13));
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(12));
        bg.setColor(primary ? GREEN : CARD);
        b.setBackground(new RippleDrawable(android.content.res.ColorStateList.valueOf(0x33FFFFFF), bg, null));
        b.setOnClickListener(click);
        return b;
    }

    // ---- the list --------------------------------------------------------------------

    private final class Adapter extends BaseAdapter {
        @Override public int getCount() { return shown.size(); }
        @Override public Object getItem(int i) { return shown.get(i).file; }
        @Override public long getItemId(int i) { return i; }

        @Override
        public View getView(int i, View reuse, ViewGroup parent) {
            Row row = reuse != null && reuse.getTag() instanceof Row ? (Row) reuse.getTag() : new Row();
            Entry entry = shown.get(i);
            File f = entry.file;
            boolean isDir = f.isDirectory();
            row.icon.setFolder(isDir);
            row.name.setText(entry.name != null ? entry.name : f.getName());
            row.detail.setText(entry.note != null ? entry.note
                    : isDir ? getString(R.string.transfer_folder) : size(f));
            row.more.setOnClickListener(v -> actions(entry));
            row.item.setOnClickListener(v -> open(entry));
            row.item.setOnLongClickListener(v -> {
                actions(entry);
                return true;
            });
            return row.item;
        }
    }

    /** One line: an icon, the name over a detail line, and the entry's own menu. */
    private final class Row {
        final LinearLayout item = new LinearLayout(TransferActivity.this);
        final Icon icon = new Icon();
        final TextView name = new TextView(TransferActivity.this);
        final TextView detail = new TextView(TransferActivity.this);
        final TextView more = new TextView(TransferActivity.this);

        Row() {
            item.setGravity(Gravity.CENTER_VERTICAL);
            item.setPadding(dp(4), 0, dp(4), 0);
            item.setMinimumHeight(dp(62));
            item.setBackground(ripple(12));
            item.setTag(this);

            FrameLayout box = new FrameLayout(TransferActivity.this);
            box.setBackground(icon);
            item.addView(box, new LinearLayout.LayoutParams(dp(40), dp(40)));

            LinearLayout texts = new LinearLayout(TransferActivity.this);
            texts.setOrientation(LinearLayout.VERTICAL);
            texts.setPadding(dp(14), 0, dp(8), 0);
            name.setTextSize(17);
            name.setTextColor(WHITE);
            name.setSingleLine();
            name.setEllipsize(TextUtils.TruncateAt.MIDDLE);
            detail.setTextSize(13);
            detail.setTextColor(GREY);
            texts.addView(name);
            texts.addView(detail);
            item.addView(texts, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            more.setText("\u22ef");
            more.setTextSize(20);
            more.setTextColor(GREY);
            more.setGravity(Gravity.CENTER);
            more.setPadding(dp(10), dp(10), dp(10), dp(10));
            item.addView(more, new LinearLayout.LayoutParams(dp(44), dp(44)));
        }
    }

    /** A folder or a document, drawn: 40 dp, rounded, tinted. */
    private final class Icon extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private boolean folder = true;

        void setFolder(boolean f) {
            if (f != folder) {
                folder = f;
                invalidateSelf();
            }
        }

        @Override public void draw(Canvas canvas) {
            float w = getBounds().width(), h = getBounds().height();
            paint.setColor(folder ? 0xFF1F3D2B : 0xFF2C2C2E);
            rect.set(0, 0, w, h);
            canvas.drawRoundRect(rect, w * 0.26f, w * 0.26f, paint);
            paint.setColor(folder ? GREEN : GREY);
            if (folder) {
                // The tab of a folder, then the folder itself.
                rect.set(w * 0.18f, h * 0.28f, w * 0.50f, h * 0.40f);
                canvas.drawRoundRect(rect, h * 0.05f, h * 0.05f, paint);
                rect.set(w * 0.18f, h * 0.34f, w * 0.82f, h * 0.72f);
                canvas.drawRoundRect(rect, h * 0.08f, h * 0.08f, paint);
            } else {
                rect.set(w * 0.28f, h * 0.20f, w * 0.72f, h * 0.80f);
                canvas.drawRoundRect(rect, h * 0.06f, h * 0.06f, paint);
                paint.setColor(0xFF2C2C2E);
                rect.set(w * 0.36f, h * 0.34f, w * 0.64f, h * 0.38f);
                canvas.drawRect(rect, paint);
                rect.set(w * 0.36f, h * 0.46f, w * 0.64f, h * 0.50f);
                canvas.drawRect(rect, paint);
                rect.set(w * 0.36f, h * 0.58f, w * 0.56f, h * 0.62f);
                canvas.drawRect(rect, paint);
            }
        }

        @Override public void setAlpha(int alpha) { paint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter cf) { paint.setColorFilter(cf); }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    private Drawable ripple(float radius) {
        GradientDrawable mask = new GradientDrawable();
        mask.setCornerRadius(dp(radius));
        mask.setColor(Color.WHITE);
        return new RippleDrawable(android.content.res.ColorStateList.valueOf(0x33FFFFFF), null, mask);
    }

    // ---- navigation ------------------------------------------------------------------

    private File location(String guest) {
        File f = IosFiles.resolve(this, guest);
        return f != null && f.isDirectory() ? f : null;
    }

    /** One folder up. At the top there is nowhere to go: leaving is the menu's own item. */
    private void up() {
        if (found != null) {  // out of a search first, back to the folder it was made in
            found = null;
            ++searchToken;  // whatever it is still walking is not wanted any more
            reload();
            return;
        }
        if (dirName != null) {  // an app's own folder: its container is not a place to show
            dirName = null;
            dir = top;
            reload();
            return;
        }
        if (atTop()) {
            toast(getString(R.string.transfer_at_top));
            return;
        }
        File parent = dir.getParentFile();
        String guest = parent == null ? null : IosFiles.guestPath(this, parent);
        dir = guest != null ? parent : top;
        reload();
    }

    private boolean atTop() {
        return dir.getAbsolutePath().equals(top.getAbsolutePath());
    }

    /** Opens a folder in the list; a row keeps the name the list gives it. */
    private void showFolder(File f) {
        found = null;
        ++searchToken;
        dir = f;
        dirName = null;
        reload();
    }

    private void open(Entry e) {
        if (e.file.isDirectory()) {
            // Only a row of "On My iPhone" that is an app's own folder keeps its name: a
            // folder found by a search is an ordinary folder of the tree.
            boolean appFolder = found == null && e.name != null;
            found = null;
            dir = e.file;
            dirName = appFolder ? e.name : null;
            reload();
        } else {
            actions(e);
        }
    }

    /**
     * Shows the folder, or a search's results.
     *
     * A search walks the tree under the folder it was started in: breadth first, hidden
     * entries skipped as the list skips them, and it stops after a number of folders that
     * says "this is a firmware, narrow it down" rather than keeping the screen waiting.
     */
    private void reload() {
        if (found != null) {
            search(found);
            return;
        }
        shown.clear();
        File[] files = dir.listFiles();
        if (files != null) {
            Arrays.sort(files, (a, b) -> {
                if (a.isDirectory() != b.isDirectory()) return a.isDirectory() ? -1 : 1;
                return a.getName().compareToIgnoreCase(b.getName());
            });
            for (File f : files) {
                if (!hidden && f.getName().startsWith(".")) continue;
                if (f.getName().endsWith(".part")) continue;  // a copy still arriving
                shown.add(new Entry(f, null, null));
            }
        }
        // Files shows each app's own Documents in "On My iPhone" as well: those folders
        // are in the apps' containers, so the shared storage has no entry for them.
        if (atTop() && topIsFilesApp) {
            String note = getString(R.string.transfer_app_folder);
            for (IosFiles.AppFolder app : IosFiles.appFolders(this))
                shown.add(new Entry(app.documents, app.name, note));
        }
        publish();
    }

    /** The list and its two lines of text, once what they show is decided. */
    private void publish() {
        title.setText(title());
        adapter.notifyDataSetChanged();
        String where = crumb();
        // A search that stopped at its limit: the line says so instead of reading as all of it.
        crumb.setText(found != null && searchCut
                ? where + "  " + getString(R.string.transfer_search_cut) : where);
        boolean nowhere = atTop() && missingFiles;
        empty.setText(nowhere ? R.string.transfer_no_files_app
                : found != null ? R.string.transfer_no_match : R.string.transfer_empty);
        empty.setVisibility(shown.isEmpty() || nowhere ? View.VISIBLE : View.GONE);
    }

    /**
     * A search of the folder shown, run off the UI thread: the tree it walks is a firmware, and
     * walking it on the UI thread would hold the list still for as long as it takes. Its
     * answers are published only if no other search was started since, and only on the UI
     * thread; a search still running when the folder changes is dropped with it.
     */
    private void search(final String words) {
        final int token = ++searchToken;
        final File from = dir;
        final boolean withHidden = hidden;
        searchCut = false;
        shown.clear();
        title.setText(title());
        crumb.setText(crumb());
        adapter.notifyDataSetChanged();
        empty.setText(R.string.transfer_searching);
        empty.setVisibility(View.VISIBLE);
        new Thread(() -> {
            final List<Entry> hits = new ArrayList<>();
            final boolean cut = searchInto(from, words, withHidden, hits);
            runOnUiThread(() -> {
                if (token != searchToken) return;  // a later search, or another folder
                shown.clear();
                shown.addAll(hits);
                searchCut = cut;
                publish();
            });
        }).start();
    }

    /**
     * The words of a search, lower case, matched against a name; true when the walk was cut
     * short, which the screen says rather than showing a short list as if it were all.
     *
     * "On My iPhone" also shows each app's own folder, which is not below the shared storage:
     * a search from there looks in those too, as the list it was started from shows them.
     */
    private boolean searchInto(File from, String words, boolean withHidden, List<Entry> out) {
        final int kFolders = 20000;
        String match = words.toLowerCase(Locale.ROOT);
        List<File> queue = new ArrayList<>();
        queue.add(from);
        if (from.getAbsolutePath().equals(top.getAbsolutePath()) && topIsFilesApp)
            for (IosFiles.AppFolder app : IosFiles.appFolders(this)) queue.add(app.documents);
        int visited = 0;
        for (int head = 0; head < queue.size(); ++head) {
            if (visited == kFolders) return true;
            File folder = queue.get(head);
            String at = IosFiles.guestPath(this, folder);
            File[] files = folder.listFiles();
            if (files == null) continue;
            ++visited;
            Arrays.sort(files, (a, b) -> a.getName().compareToIgnoreCase(b.getName()));
            for (File f : files) {
                if (!withHidden && f.getName().startsWith(".")) continue;
                if (f.getName().toLowerCase(Locale.ROOT).contains(match)) {
                    String where = at == null ? null : at + (at.endsWith("/") ? "" : "/");
                    out.add(new Entry(f, f.getName(), where));
                }
                if (f.isDirectory()) queue.add(f);
            }
        }
        return false;
    }

    /** "My iPhone" at the top, else the folder's own name. */
    private String title() {
        if (dirName != null) return dirName;
        if (atTop()) return getString(topIsFilesApp ? R.string.transfer_media : R.string.transfer_root_title);
        String name = dir.getName();
        return name.isEmpty() ? "/" : name;
    }

    /** The path, written as the Files app writes it ("My iPhone / a / b"). */
    private String crumb() {
        if (dirName != null) return getString(R.string.transfer_media) + " / " + dirName;
        if (found != null) {
            String where = IosFiles.guestPath(this, dir);
            return getString(R.string.transfer_search_note, found, where == null ? "/" : where);
        }
        String guest = IosFiles.guestPath(this, dir);
        if (guest == null) return "/";
        String shownPath = guest;
        File filesApp = IosFiles.filesApp(this);
        String shared = filesApp == null ? null : IosFiles.guestPath(this, filesApp);
        if (shared != null && guest.startsWith(shared)) {
            String rest = guest.substring(shared.length());
            shownPath = getString(R.string.transfer_media) + (rest.replace("/", " / "));
        } else if (guest.equals(HOME)) {
            return getString(R.string.transfer_root_summary);
        }
        return shownPath.isEmpty() ? getString(R.string.transfer_media) : shownPath;
    }

    private void menu() {
        final List<String> items = new ArrayList<>();
        items.add(getString(R.string.transfer_media));
        items.add(getString(R.string.transfer_home));
        items.add(getString(R.string.transfer_search));
        items.add(getString(R.string.transfer_go_path));
        items.add(hidden ? getString(R.string.transfer_hide_hidden) : getString(R.string.transfer_show_hidden));
        items.add(getString(R.string.transfer_pick_folder));
        items.add(getString(R.string.transfer_receive));
        items.add(getString(R.string.transfer_exit));
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setItems(items.toArray(new String[0]), (d, which) -> {
                    if (which == 0) {
                        File filesApp = IosFiles.filesApp(this);
                        if (filesApp != null && filesApp.isDirectory()) {
                            found = null;
                            ++searchToken;
                            dir = filesApp;
                            dirName = null;
                            reload();
                        } else {
                            toast(getString(R.string.transfer_no_files_app));
                        }
                    } else if (which == 1) {
                        File root = location(HOME);
                        if (root != null) {
                            found = null;
                            ++searchToken;
                            dir = root;
                            dirName = null;  // the folder shown is the tree's, not an app's
                            choseTop = true;  // the firmware root, asked for by name
                            reload();
                        }
                    } else if (which == 2) {
                        ask(R.string.transfer_search_hint, text -> {
                            // A search still walking is dropped with the one it belongs to:
                            // its answer would otherwise arrive over the folder listing.
                            ++searchToken;
                            found = text.trim().isEmpty() ? null : text.trim();
                            reload();
                        });
                    } else if (which == 3) {
                        ask(R.string.transfer_go_path_hint, this::goTo);
                    } else if (which == 4) {
                        hidden = !hidden;
                        reload();
                    } else if (which == 5) {
                        pick(true);
                    } else if (which == 6) {
                        receiveAll();
                    } else {
                        finish();
                    }
                }).show();
    }

    /** One line of text, then a callback with it. */
    private void ask(int hint, java.util.function.Consumer<String> then) {
        final android.widget.EditText box = new android.widget.EditText(this);
        box.setHint(hint);
        box.setSingleLine();
        box.setTextColor(WHITE);
        box.setHintTextColor(GREY);
        int pad = dp(16);
        box.setPadding(pad, pad, pad, pad);
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setView(box)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok, (d, w) -> then.accept(box.getText().toString().trim()))
                .show();
    }

    /**
     * Goes to a typed path: a folder is shown, a file gets its menu. The path is the guest's,
     * so what iOS shows as "My iPhone / a" is accepted as the path it really is, both the
     * firmware's (/private/var/...) and the same path reached through /var.
     */
    private void goTo(String guest) {
        if (guest == null || guest.isEmpty()) return;
        String path = guest.startsWith("/") ? guest : "/" + guest;
        File f = IosFiles.resolve(this, path);
        if (f == null || !f.exists()) {
            // "My iPhone / a / b": the name the screen shows, as the path it is.
            File filesApp = IosFiles.filesApp(this);
            String shared = filesApp == null ? null : IosFiles.guestPath(this, filesApp);
            String named = getString(R.string.transfer_media);
            if (shared != null && (path.equals("/" + named) || path.startsWith("/" + named + "/")))
                f = IosFiles.resolve(this, shared + path.substring(named.length() + 1));
        }
        if (f == null || !f.exists()) {
            toast(getString(R.string.transfer_no_such_path, path));
            return;
        }
        found = null;
        ++searchToken;
        dirName = null;
        if (f.isDirectory()) {
            dir = f;
            choseTop = true;  // a place typed out is one the user asked for
            reload();
        } else {
            dir = f.getParentFile() != null ? f.getParentFile() : dir;
            reload();
            actions(new Entry(f, null, null));
        }
    }

    /** What can be done with one entry: open it, copy it either way, or delete it. */
    private void actions(final Entry entry) {
        final File f = entry.file;
        final List<String> items = new ArrayList<>();
        if (f.isDirectory()) items.add(getString(R.string.transfer_open));
        items.add(getString(R.string.transfer_copy_android));
        items.add(getString(R.string.transfer_delete));
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle(entry.name != null ? entry.name : f.getName())
                .setItems(items.toArray(new String[0]), (d, which) -> {
                    String picked = items.get(which);
                    if (picked.equals(getString(R.string.transfer_open))) showFolder(f);
                    else if (picked.equals(getString(R.string.transfer_copy_android))) copyOne(f, entry.name);
                    else confirmDelete(f);
                }).show();
    }

    private void confirmDelete(final File f) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setMessage(getString(R.string.transfer_delete_confirm, f.getName()))
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.transfer_delete, (d, w) -> delete(f))
                .show();
    }

    // ---- Android to iOS --------------------------------------------------------------

    /**
     * Android's picker, for files or for a folder. The folder the copy goes to is kept here,
     * not read again when the answer arrives: the screen can be recreated while the picker is
     * open, and the copy belongs where it was started.
     */
    private void pick(boolean folder) {
        // Nothing to send into: the screen is not at "On My iPhone", whose absence is what
        // the list is saying. Copying into the firmware root instead would be somewhere iOS
        // shows nothing.
        if (!TransferNames.maySendInto(atTop(), missingFiles, choseTop)) {
            toast(getString(R.string.transfer_no_files_app));
            return;
        }
        Intent i = new Intent(folder ? Intent.ACTION_OPEN_DOCUMENT_TREE : Intent.ACTION_OPEN_DOCUMENT);
        if (!folder) {
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        }
        target = IosFiles.guestPath(this, dir);
        try {
            startActivityForResult(i, folder ? PICK_FOLDER : PICK);
        } catch (RuntimeException e) {
            toast(getString(R.string.transfer_no_picker));
        }
    }

    /**
     * Where a copy that was being picked goes: the folder it was started from, or null.
     *
     * Null, not the folder shown now: the picker can outlive what it was opened from (an app
     * deleted, a folder renamed, a rotation), and a copy sent to wherever the screen happens
     * to be instead is a copy in a place the user did not choose.
     */
    private File target() {
        File f = target == null ? null : IosFiles.resolve(this, target);
        return f != null && f.isDirectory() ? f : null;
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null) return;
        if (request == PICK_FOLDER) {
            final File into = target();
            if (into == null) toast(getString(R.string.transfer_no_target));
            else if (data.getData() != null) copyTree(data.getData(), into);
            return;
        }
        if (request != PICK) return;
        List<Uri> uris = new ArrayList<>();
        if (data.getClipData() != null) {
            for (int k = 0; k < data.getClipData().getItemCount(); ++k) uris.add(data.getClipData().getItemAt(k).getUri());
        } else if (data.getData() != null) {
            uris.add(data.getData());
        }
        final File into = target();
        if (into == null) {
            toast(getString(R.string.transfer_no_target));
            return;
        }
        new Thread(() -> {
            int done = 0;
            String failed = null;
            for (Uri u : uris) {
                try {
                    IosFiles.put(TransferActivity.this, u, into);
                    ++done;
                } catch (IOException | RuntimeException e) {
                    failed = String.valueOf(e.getMessage());
                }
            }
            final int n = done;
            final String why = failed;
            runOnUiThread(() -> {
                if (why != null) toast(getString(R.string.transfer_failed, why));
                else toast(getString(R.string.transfer_sent, n));
                reload();
            });
        }).start();
    }

    /** A folder of Android's, with everything below it: the picker's tree, walked. */
    private void copyTree(final Uri tree, final File into) {
        new Thread(() -> {
            int done = 0;
            String why = null;
            try {
                done = copyChildren(tree, into);
            } catch (IOException | RuntimeException e) {
                why = String.valueOf(e.getMessage());
            }
            final int n = done;
            final String failed = why;
            runOnUiThread(() -> {
                if (failed != null) toast(getString(R.string.transfer_failed, failed));
                else toast(getString(R.string.transfer_sent, n));
                reload();
            });
        }).start();
    }

    /**
     * Copies one directory of a picked tree into `into`, returning how many files.
     *
     * The tree the picker returns is named differently from the folders below it: its own id
     * is content://authority/tree/ID, while a folder inside it is
     * content://authority/tree/ID/document/ID2. DocumentsContract.getDocumentId answers only
     * for the second and throws for the first, which is why a folder import failed before it
     * copied anything.
     */
    private int copyChildren(Uri parent, File into) throws IOException {
        String id = TransferNames.treeRoot(parent.getPathSegments())
                ? DocumentsContract.getTreeDocumentId(parent)
                : DocumentsContract.getDocumentId(parent);
        Uri kids = DocumentsContract.buildChildDocumentsUriUsingTree(parent, id);
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
        int n = 0;
        try (Cursor cur = getContentResolver().query(kids, columns, null, null, null)) {
            if (cur == null) return 0;
            while (cur.moveToNext()) {
                String docId = cur.getString(0);
                String name = cur.getString(1);
                String mime = cur.getString(2);
                if (docId == null) continue;
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(parent, docId);
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    // Made here, under a name of its own: two folders whose names only look
                    // alike once they are file names get a directory each.
                    File sub = TransferNames.mkdir(into, name);
                    n += copyChildren(doc, sub);
                } else {
                    IosFiles.put(this, doc, into, name);
                    ++n;
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot walk " + parent, e);
            throw new IOException(String.valueOf(e.getMessage()));
        }
        return n;
    }

    // ---- iOS to Android --------------------------------------------------------------

    /**
     * Copies one entry, under `shown` when the list shows it under a name of its own: an app's
     * folder is called what the app calls itself, and that name is the only thing that says
     * which app a file of the copy came from.
     */
    private void copyOne(final File f, final String shown) {
        new Thread(() -> {
            try {
                // A file asked for itself is copied even when it is hidden - it is the one
                // the user named. A folder is walked by the list's own rule, as the export
                // and "Copy all" walk it, so that a hidden entry is left out where it is
                // not being shown.
                final boolean withHidden = !f.isDirectory() || hidden;
                final int n = pull(f, withHidden, null, true, shown);
                runOnUiThread(() -> {
                    toast(getString(R.string.transfer_received, n));
                    reload();
                });
            } catch (IOException | RuntimeException e) {
                runOnUiThread(() -> toast(getString(R.string.transfer_failed, String.valueOf(e.getMessage()))));
            }
        }).start();
    }

    /** Every file of the folder shown, a folder's own files included. */
    private void receiveAll() {
        // The same refusal as Send here: at a top with no "On My iPhone" the folder shown is
        // the firmware root, and copying all of that is not what the screen offers.
        if (!TransferNames.maySendInto(atTop(), missingFiles, choseTop)) {
            toast(getString(R.string.transfer_no_files_app));
            return;
        }
        final File from = dir;
        // The visibility the copy is made with is the one it was started with: a later toggling
        // of it cannot change a walk that is already running.
        final boolean withHidden = hidden;
        // At "On My iPhone" that is the whole of what the list shows: the shared storage
        // and each app's own folder, which is not below it.
        final List<File> also = new ArrayList<>();
        final List<String> alsoName = new ArrayList<>();
        if (atTop() && topIsFilesApp)
            for (IosFiles.AppFolder app : IosFiles.appFolders(this)) {
                also.add(app.documents);
                alsoName.add(app.name);
            }
        new Thread(() -> {
            int n = 0;
            String why = null;
            try {
                // Each entry of the folder shown is a copy of its own, so the folder's own
                // name is not a level of Downloads/iDroid that "Copy all" invents. A row of
                // "On My iPhone" that is an app's folder is copied under its shown name, and
                // none of these is a link the user named: the list shows them as they are.
                File[] kids = from.listFiles();
                if (kids != null) for (File kid : kids) {
                    if (kid.getName().endsWith(".part")) continue;  // a copy still arriving
                    if (!withHidden && kid.getName().startsWith(".")) continue;
                    n += pull(kid, withHidden, null, false, null);
                }
                // An app's folder keeps its name in Downloads/iDroid: it is not below "On My
                // iPhone", so nothing else says which app a file came from.
                for (int i = 0; i < also.size(); ++i)
                    n += pullContents(also.get(i), withHidden, TransferNames.safe(alsoName.get(i), "folder"));
            } catch (IOException | RuntimeException e) {
                why = String.valueOf(e.getMessage());
            }
            final int got = n;
            final String failed = why;
            runOnUiThread(() -> {
                if (failed != null) toast(getString(R.string.transfer_failed, failed));
                else if (got == 0) toast(getString(R.string.transfer_nothing_new));
                else toast(getString(R.string.transfer_received, got));
            });
        }).start();
    }

    /**
     * Copies a file, or a folder with what it holds, into Android's Downloads/iDroid under
     * `into`, returning how many files. The folder structure is kept, so two files of one
     * name in two folders stay two files.
     *
     * A folder is walked by the rule the list keeps: hidden entries are left out unless they
     * are being shown, and a copy still arriving is left out always.
     *
     * `chosen`: this entry is one the user named - the one the list was asked to copy, or one
     * of the folder shown that "Copy all" copies. Only such an entry may be a symbolic link,
     * because the list shows it as what it points at (/var/mobile is one such link). A link
     * below it is left out rather than followed: it may point back at a folder that holds it,
     * which is a walk with no end, or out of the tree the user asked for.
     */
    private int pull(File f, boolean withHidden, String into, boolean chosen, String shown)
            throws IOException {
        if (!TransferNames.mayCopy(kind(f, chosen))) return 0;  // a pipe, a socket, or a link below
        // The list may show an entry under a name of its own - an app's folder is called what
        // the app calls itself - and that is the name its copy takes.
        String name = shown != null ? shown : f.getName();
        if (f.isDirectory()) return pullContents(f, withHidden, TransferNames.under(into, name));
        IosFiles.pull(this, f, into, name);
        return 1;
    }

    /**
     * Copies what a folder holds into Downloads/iDroid/`into`, returning how many files.
     *
     * Two folders of one name cannot be here (a folder holds one entry of a name), but two
     * names can become one export name - "a/b" and "a_b" both do - so the names taken at this
     * level are kept and a later one is given a free one. A folder with nothing to copy in it
     * is not made: MediaStore makes a folder as part of inserting a file, and there is no
     * other way to make one in Downloads.
     */
    private int pullContents(File dir, boolean withHidden, String into) throws IOException {
        File[] files = dir.listFiles();
        if (files == null) return 0;
        java.util.Set<String> taken = new java.util.HashSet<>();
        int n = 0;
        for (File c : files) {
            if (c.getName().endsWith(".part")) continue;  // a copy still arriving
            if (!withHidden && c.getName().startsWith(".")) continue;
            String shown = c.isDirectory() ? TransferNames.uniqueIn(taken, c.getName()) : null;
            n += pull(c, withHidden, into, false, shown);
        }
        return n;
    }

    /**
     * An entry's kind (st_mode's file-type bits); 0 if it cannot be asked. Whether a link is
     * asked through is `follow`: an entry the user named is, because the list shows it as
     * what it points at, and one below such an entry is not - it is the link itself, which a
     * copy leaves out.
     */
    private static int kind(File f, boolean follow) {
        try {
            return (follow ? android.system.Os.stat(f.getPath()) : android.system.Os.lstat(f.getPath())).st_mode;
        } catch (android.system.ErrnoException e) {
            return 0;
        }
    }

    private void delete(final File f) {
        new Thread(() -> {
            final String why = deleteTree(f);
            runOnUiThread(() -> {
                if (why != null) toast(getString(R.string.transfer_delete_failed, f.getName()) + ": " + why);
                reload();
            });
        }).start();
    }

    /**
     * Removes a file or a folder with what it holds; null, or why it could not.
     *
     * The reason is worth carrying: a deletion here is this app's own write to the tree, not
     * the guest's, so a refusal names the host's problem (a folder this app may not write in,
     * a file owned by someone else), which is a different one from the guest's -43. File's own
     * delete() drops the errno, so the two calls that keep it are used directly.
     */
    private static String deleteTree(File f) {
        // A link is removed, not walked: what it points at is somewhere else, and a folder
        // this app may write in can hold one that points at a folder it may not.
        boolean link = java.nio.file.Files.isSymbolicLink(f.toPath());
        File[] files = f.isDirectory() && !link ? f.listFiles() : null;
        if (files != null) {
            for (File c : files) {
                String why = deleteTree(c);
                if (why != null) return why;
            }
        }
        try {
            android.system.Os.remove(f.getPath());  // remove(3): a file, or a folder now empty
            return null;
        } catch (android.system.ErrnoException e) {
            return e.errno + " " + e.getMessage();
        } catch (RuntimeException e) {
            return String.valueOf(e.getMessage());
        }
    }

    // ---- odds and ends ---------------------------------------------------------------

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private void toast(String text) {
        Toast.makeText(this, text, Toast.LENGTH_LONG).show();
    }

    private static String size(File f) {
        long n = f.length();
        if (n < 1024) return n + " B";
        if (n < 1024 * 1024) return String.format(Locale.ROOT, "%.1f KB", n / 1024.0);
        if (n < 1024L * 1024 * 1024) return String.format(Locale.ROOT, "%.1f MB", n / 1048576.0);
        return String.format(Locale.ROOT, "%.1f GB", n / 1073741824.0);
    }
}
