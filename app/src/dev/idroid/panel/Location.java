// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

/**
 * This device's location, for iOS's: Android's fixes, a second apart, written to
 * /private/var/idroid/location in the root, where the location bridge in iOS
 * (guest/location/idroid-locationd.m, which has the format) hands them to locationd.
 * A file, not a message: the bridge has the last fix whenever it starts. Runs while the
 * screen is shown, with the location permission (MainActivity asks for it). When it stops, or
 * has no permission, the file says so ("0 SEQ"), and the bridge ends the simulated location:
 * iOS is not left with a place the phone no longer vouches for.
 */
final class Location {
    private static final String TAG = "iDroid";
    private static final long INTERVAL_MS = 1000;
    /**
     * A fix closer than this to the last is not delivered: a phone lying still writes nothing,
     * and iOS's bridge, which replaces its fix only for one 25 m away (or a minute old), reads
     * nothing new.
     */
    private static final float MIN_METRES = 10;
    /** Android's last known fix is used at start only if it is younger than this. */
    private static final long LAST_KNOWN_MAX_AGE_NS = 2 * 60 * 1_000_000_000L;

    private final File file, fresh;
    private final LocationManager manager;
    private HandlerThread thread;
    private LocationListener listener;
    private long seq;  // grows across app processes too: the bridge skips a fix it has had
    private long lastNanos = Long.MIN_VALUE;  // elapsed realtime of the fix written last
    private final java.util.List<String> providers = new java.util.ArrayList<>();  // the ones asked
    private boolean disabled;  // Android's location is off: "no fix" said, fixes dropped until it is on

    Location(Context c) {
        File dir = new File(Kernel.home(c), "root/private/var/idroid");
        file = new File(dir, "location");
        fresh = new File(dir, "location.new");
        manager = (LocationManager) c.getSystemService(Context.LOCATION_SERVICE);
        // A fix left by an app process that was killed, not stopped, is not iOS's location now.
        if (file.exists()) off();
    }

    static boolean permitted(Context c) {
        return c.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED ||
                c.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
    }

    @SuppressWarnings("MissingPermission")  // permitted() first
    synchronized void start(Context c) {
        if (listener != null) return;
        if (manager == null || !permitted(c)) {
            off();
            return;
        }
        lastNanos = Long.MIN_VALUE;
        thread = new HandlerThread("location");
        thread.start();
        Handler handler = new Handler(thread.getLooper());
        // Every method, not a lambda: before Android 11 the others are not default methods.
        listener = new LocationListener() {
            @Override public void onLocationChanged(android.location.Location l) { write(l); }
            @Override public void onStatusChanged(String provider, int status, android.os.Bundle extras) { }
            @Override public void onProviderEnabled(String provider) { availability(); }
            @Override public void onProviderDisabled(String provider) { availability(); }
        };
        // The fused provider (Android 12) mixes GPS, Wi-Fi and the cell network; before it,
        // GPS outdoors and the network's indoors, the better of the two as they come.
        boolean any = false;
        providers.clear();
        disabled = false;
        if (android.os.Build.VERSION.SDK_INT >= 31 && manager.hasProvider(LocationManager.FUSED_PROVIDER)) {
            providers.add(LocationManager.FUSED_PROVIDER);
        } else {
            providers.add(LocationManager.GPS_PROVIDER);
            providers.add(LocationManager.NETWORK_PROVIDER);
        }
        for (String provider : providers) {
            try {
                manager.requestLocationUpdates(provider, INTERVAL_MS, MIN_METRES, listener, thread.getLooper());
                any = true;
                android.location.Location last = manager.getLastKnownLocation(provider);
                if (last != null && android.os.SystemClock.elapsedRealtimeNanos() - last.getElapsedRealtimeNanos() <= LAST_KNOWN_MAX_AGE_NS)
                    handler.post(() -> write(last));
            } catch (IllegalArgumentException | SecurityException e) {
                Log.w(TAG, "no location from " + provider, e);
            }
        }
        if (!any) stop();
        else availability();
    }

    /**
     * Android's location switched off (Quick Settings) while this runs: iOS is told there is no
     * fix, and fixes still queued are dropped; switched on again, the next fix goes as usual.
     */
    private synchronized void availability() {
        if (listener == null || manager == null) return;
        boolean on = false;
        for (String p : providers) {
            try {
                on |= manager.isProviderEnabled(p);
            } catch (RuntimeException e) {
                // not known: not counted
            }
        }
        if (!on && !disabled) {
            disabled = true;
            off();
        } else if (on && disabled) {
            disabled = false;
            lastNanos = Long.MIN_VALUE;
        }
    }

    /** Stops collecting and tells the bridge there is no fix any more. */
    synchronized void stop() {
        if (listener != null && manager != null) manager.removeUpdates(listener);
        listener = null;
        if (thread != null) thread.quitSafely();
        thread = null;
        off();
    }

    private synchronized void off() {
        seq = Math.max(seq + 1, System.currentTimeMillis());
        put(String.format(Locale.ROOT, "0 %d\n", seq));
    }

    private synchronized void write(android.location.Location l) {
        if (listener == null || disabled) return;  // after stop(), or with Android's location off
        // Providers and the last known fix can arrive out of order: an older fix never
        // replaces a newer one.
        long nanos = l.getElapsedRealtimeNanos();
        if (nanos <= lastNanos) return;
        lastNanos = nanos;
        double vacc = l.hasVerticalAccuracy() && l.hasAltitude() ? l.getVerticalAccuracyMeters() : -1;
        seq = Math.max(seq + 1, System.currentTimeMillis());
        put(String.format(Locale.ROOT, "2 %d %d %.7f %.7f %.1f %.1f %.1f %.2f %.1f\n",
                seq, l.getTime(), l.getLatitude(), l.getLongitude(), l.hasAltitude() ? l.getAltitude() : 0.0,
                l.hasAccuracy() ? l.getAccuracy() : -1.0, vacc,
                l.hasSpeed() ? l.getSpeed() : -1.0, l.hasBearing() ? l.getBearing() : -1.0));
    }

    private void put(String line) {
        try {
            file.getParentFile().mkdirs();
            try (FileOutputStream out = new FileOutputStream(fresh)) {
                out.write(line.getBytes(StandardCharsets.US_ASCII));
            }
            if (!fresh.renameTo(file)) throw new IOException("cannot put " + file + " in place");
        } catch (IOException e) {
            Log.w(TAG, "cannot write the location", e);
        }
    }
}
