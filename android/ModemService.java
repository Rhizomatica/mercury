// SPDX-License-Identifier: GPL-3.0-or-later
//
// A foreground service that keeps Mercury's engine running while the app is
// not on screen.  Android gives a background app no microphone audio (it
// records silence), freezes it, and stops it after a while for "excessive
// CPU"; while a foreground service runs, with its ongoing notification, the
// app keeps its audio and stays alive.  That lets another app on the same
// phone use Mercury over the TNC port, and keeps long receive sessions going
// with the screen off.
//
// It does nothing else: the engine stays where it is, in the app's process.
// Go starts it once the engine runs and the microphone is granted, and stops
// it at shutdown (service_android.go).  Removing Mercury from the recent apps
// stops it too (stopWithTask in AndroidManifest.xml.in).
//
// fyne packages no Java of its own, so this class is compiled and merged into
// the dex that the fyne tool embeds, when the Makefile builds that tool
// (FYNE_ANDROID).
package org.rhizomatica.mercury;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

public class ModemService extends Service {
    private static final String CHANNEL = "modem";
    private static final int ID = 1;

    // The service is up, with its notification (ControlActivity tells the
    // app that asked for Mercury only then).
    static volatile boolean foreground;

    // Called from Go, also when it already runs (it only shows its
    // notification again).  Null, or why Android refused to start it.
    //
    // startService(), not startForegroundService(): the latter is a promise
    // to call startForeground(), and Android kills an app that breaks it.
    // startService() promises nothing, so a refusal in onStartCommand can
    // only leave the app without the service.  Android allows it while the
    // app is on screen, the only time a microphone service may start anyway.
    public static String start(Context ctx) {
        if (ctx.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            return "the microphone is not granted";
        }
        try {
            ctx.startService(new Intent(ctx, ModemService.class));
            return null;
        } catch (RuntimeException e) {
            return e.toString();
        }
    }

    public static void stop(Context ctx) {
        ctx.stopService(new Intent(ctx, ModemService.class));
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        try {
            if (Build.VERSION.SDK_INT >= 30) {
                startForeground(ID, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE);
            } else {
                startForeground(ID, notification());
            }
            foreground = true;
        } catch (RuntimeException e) {
            // Not allowed now (the app not on screen any more): the engine
            // carries on without the service, and Go starts it again when
            // Mercury is back on screen.
            Log.w("Mercury", "ModemService: no foreground service now: " + e);
            foreground = false;
            stopSelf();
        }
        // Not sticky: only the app starts it, never Android on its own.
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        foreground = false;
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private Notification notification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Modem", NotificationManager.IMPORTANCE_LOW));
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setContentTitle("Mercury modem is running")
                .setContentText("Listening; it transmits only when asked to.")
                .setSmallIcon(getApplicationInfo().icon)
                .setOngoing(true);
        Intent open = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (open != null) {
            b.setContentIntent(PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE));
        }
        return b.build();
    }
}
