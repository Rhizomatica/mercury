// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lets another app start and stop Mercury (docs/ANDROID-CONTROL.md), so that
// a TNC client on the same phone can bring the modem up for a session without
// sending the operator from one app to the other.
//
// It is exported, behind the permission org.rhizomatica.mercury.permission.CONTROL,
// which the operator grants to the other app.  An activity, not a service or
// a broadcast, for two reasons: Android starts a microphone service only for
// an app that is on screen, and Mercury's engine needs fyne's activity
// (GoNativeActivity) to have been created.  So when Mercury isn't running,
// this activity opens it, and Mercury goes behind the other app again once
// the engine is up; when it is running, nothing of it comes on screen.
//
// Go takes the requests one by one (next) and answers them (answer):
// control_android.go.
package org.rhizomatica.mercury;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.app.Application;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.widget.FrameLayout;
import android.widget.TextView;
import java.security.SecureRandom;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.LinkedBlockingQueue;

public class ControlActivity extends Activity {
    private static final String TAG = "Mercury";
    private static final String START = "org.rhizomatica.mercury.action.START";
    private static final String STOP = "org.rhizomatica.mercury.action.STOP";
    private static final String CALLSIGN = "org.rhizomatica.mercury.extra.CALLSIGN";
    private static final String TNC_PORT = "org.rhizomatica.mercury.extra.TNC_PORT";
    private static final String BANDWIDTH = "org.rhizomatica.mercury.extra.BANDWIDTH";
    private static final String ERROR = "org.rhizomatica.mercury.extra.ERROR";
    // The result of a refused request; RESULT_OK is a done one, and
    // RESULT_CANCELED one the operator called off.
    private static final int RESULT_REFUSED = RESULT_FIRST_USER;

    private static final class Request {
        int id;
        boolean start;
        String callsign = "";
        int port;
        int bandwidth;
        String caller;
        // This request opened Mercury, which goes back behind the caller.
        boolean opened;
        int tries;              // at opening it (the main thread only)
        volatile boolean answered;
        // From here on: the main thread only.
        ControlActivity shown;
        String error;
        int tncPort;
    }

    private static final LinkedBlockingQueue<Request> queue = new LinkedBlockingQueue<>();
    // Until its activity is finished: answered, or called off by the operator.
    private static final Map<Integer, Request> pending = new ConcurrentHashMap<>();
    private static int lastId;
    // Mercury's Go side has asked for requests (the main thread only).  Having
    // opened Mercury is not enough: a prompt left open, say, can hold it up.
    private static boolean mercuryRuns;

    // Tells this process from an earlier one, in which the ids were others'.
    private static final long process = new SecureRandom().nextLong();

    // Mercury's own activity, watched from the first time a start opens it.
    private static boolean watched;
    private static volatile int paused;         // times
    private static volatile boolean resumed;    // both false before its first time on screen
    private static volatile boolean covered;

    private Request request;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        if (saved != null) {
            // Created again (Android had destroyed it under Mercury's
            // screen): the same request.  Unknown after the process ended.
            request = saved.getLong("process") == process ? pending.get(saved.getInt("id")) : null;
            if (request == null) {
                finish();
                return;
            }
            request.shown = this;
            if (request.answered) {
                deliver();
            } else {
                show(request.start ? "Starting Mercury\u2026" : "Stopping Mercury\u2026");
            }
            return;
        }

        Request r = new Request();
        String problem;
        try {
            problem = read(getIntent(), r);
        } catch (RuntimeException e) {
            problem = "the request cannot be read";     // extras of an unknown class
        }
        r.id = ++lastId;
        r.caller = getCallingPackage();
        r.shown = this;
        request = r;
        pending.put(r.id, r);
        if (problem != null) {
            settle(r, problem, 0);
            return;
        }
        if (!r.start && !mercuryRuns && !starting()) {
            settle(r, null, 0);         // nothing to stop
            return;
        }
        r.opened = r.start && !mercuryRuns;
        queue.add(r);
        if (r.start) {
            show("Starting Mercury\u2026");
            return;
        }
        // A stop is answered at once.  Should it not be, let the operator see
        // what covers the other app.
        new Handler(Looper.getMainLooper()).postDelayed(new Runnable() {
            @Override
            public void run() {
                if (!isFinishing() && !request.answered) {
                    show("Stopping Mercury\u2026");
                }
            }
        }, 500);
    }

    // Opens Mercury for a start.  Here, not in onCreate: back on screen with
    // Mercury still not running (the operator closed a prompt that an earlier
    // run had left in front of it, say), it takes another try.  With Mercury
    // running but not granted the microphone, the operator has just refused
    // it, or Mercury waits for the answer: the start is refused.
    @Override
    protected void onResume() {
        super.onResume();
        if (request == null || !request.start || request.answered) {
            return;
        }
        if (mercuryRuns) {
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
                settle(request, "Mercury may not use the microphone: open Mercury and allow it", 0);
            }
            return;
        }
        if (++request.tries > 3) {
            settle(request, "Mercury did not open", 0);
            return;
        }
        if (!watched) {
            watched = true;
            getApplication().registerActivityLifecycleCallbacks(watcher);
        }
        Intent open = getPackageManager().getLaunchIntentForPackage(getPackageName());
        open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(open);
    }

    private static final Application.ActivityLifecycleCallbacks watcher = new Application.ActivityLifecycleCallbacks() {
        private boolean mercury(Activity a) {
            return !(a instanceof ControlActivity);
        }

        @Override
        public void onActivityPaused(Activity a) {
            if (mercury(a)) {
                resumed = false;
                paused++;
                covered = true;
            }
        }

        @Override
        public void onActivityResumed(Activity a) {
            if (mercury(a)) {
                covered = false;
                resumed = true;
            }
        }

        @Override
        public void onActivityCreated(Activity a, Bundle b) {}

        @Override
        public void onActivityStarted(Activity a) {}

        @Override
        public void onActivityStopped(Activity a) {}

        @Override
        public void onActivitySaveInstanceState(Activity a, Bundle b) {}

        @Override
        public void onActivityDestroyed(Activity a) {}
    };

    // A start that Go has not taken up yet.
    private static boolean starting() {
        for (Request r : queue) {
            if (r.start && pending.containsKey(r.id)) {
                return true;
            }
        }
        return false;
    }

    // Fills r from the intent.  Null, or what is wrong with it.
    private static String read(Intent in, Request r) {
        String action = in.getAction();
        r.start = START.equals(action);
        if (!r.start) {
            return STOP.equals(action) ? null : "unknown action";
        }
        // All of them optional.  Of the wrong type is wrong, not absent.
        Object callsign = extra(in, CALLSIGN), port = extra(in, TNC_PORT), bandwidth = extra(in, BANDWIDTH);
        if (callsign != null) {
            // What a CALL can carry (docs/TNC.md, MYCALL).
            if (!(callsign instanceof String) || !((String) callsign).matches("[A-Za-z0-9-]{1,14}")) {
                return "CALLSIGN must be a string of 1 to 14 letters, digits and hyphens";
            }
            r.callsign = (String) callsign;
        }
        if (port != null) {
            // Its data port is the next one; an app can't open those below 1024.
            if (!(port instanceof Integer) || (Integer) port < 1024 || (Integer) port > 65534) {
                return "TNC_PORT must be an int from 1024 to 65534";
            }
            r.port = (Integer) port;
        }
        if (bandwidth != null) {
            if (!bandwidth.equals(500) && !bandwidth.equals(2300) && !bandwidth.equals(2750)) {
                return "BANDWIDTH must be the int 500, 2300 or 2750";
            }
            r.bandwidth = (Integer) bandwidth;
        }
        return null;
    }

    private static Object extra(Intent in, String name) {
        Bundle b = in.getExtras();
        return b == null ? null : b.get(name);
    }

    private void show(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(18);
        t.setTextColor(Color.WHITE);
        t.setBackgroundColor(0xE0202020);
        int pad = (int) (24 * getResources().getDisplayMetrics().density);
        t.setPadding(pad, pad, pad, pad);
        FrameLayout f = new FrameLayout(this);
        f.addView(t, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        setContentView(f);
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        if (request != null) {
            out.putInt("id", request.id);
            out.putLong("process", process);
        }
    }

    @Override
    protected void onDestroy() {
        if (request != null && request.shown == this) {
            request.shown = null;
            if (isFinishing()) {
                pending.remove(request.id);
                queue.remove(request);
            }
        }
        super.onDestroy();
    }

    private static void settle(Request r, String error, int tncPort) {
        if (r.answered) {
            return;
        }
        r.answered = true;
        queue.remove(r);
        r.error = error;
        r.tncPort = tncPort;
        if (error != null) {
            Log.w(TAG, "ControlActivity: refused: " + error);
        }
        if (r.shown != null) {
            r.shown.deliver();
        }
    }

    private void deliver() {
        Intent data = new Intent();
        if (request.error != null) {
            data.putExtra(ERROR, request.error);
        }
        if (request.tncPort > 0) {
            data.putExtra(TNC_PORT, request.tncPort);
        }
        setResult(request.error == null ? RESULT_OK : RESULT_REFUSED, data);
        finish();
    }

    // ---- For Go, on its own threads ----

    // The next request, "id\nstart|stop\ncallsign\nport\nbandwidth\ncaller";
    // null when there is none and wait is false.
    public static String next(boolean wait) {
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                mercuryRuns = true;
            }
        });
        try {
            Request r = wait ? queue.take() : queue.poll();
            return r == null ? null : r.id + "\n" + (r.start ? "start" : "stop") + "\n" + r.callsign
                    + "\n" + r.port + "\n" + r.bandwidth + "\n"
                    + (r.caller == null ? "another app" : r.caller);
        } catch (InterruptedException e) {
            return null;
        }
    }

    // The questions of control_android.go, all of them int name(int).

    // 0 once the request is answered, or the operator has called it off.
    public static int waiting(int id) {
        Request r = pending.get(id);
        return r != null && !r.answered ? 1 : 0;
    }

    public static int startWaiting(int unused) {
        for (Request r : pending.values()) {
            if (r.start && !r.answered) {
                return 1;
            }
        }
        return 0;
    }

    public static int serviceUp(int unused) {
        return ModemService.foreground ? 1 : 0;
    }

    // A prompt over Mercury pauses it, and it resumes when the prompt is gone,
    // whether answered, closed, or never shown because of an earlier refusal.
    // One that is up already counts too (Android asks about notifications by
    // itself in an app with an older target): the next prompt comes over it,
    // and does not pause Mercury again.
    public static int timesPaused(int unused) {
        return covered ? paused - 1 : paused;
    }

    public static int backSince(int timesPaused) {
        return paused > timesPaused && resumed ? 1 : 0;
    }

    // Answers a request: error "" for done.  mercury is Mercury's own
    // activity, which goes to the back if the request had opened it.
    public static void answer(final Context mercury, final int id, final String error, final int tncPort) {
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                Request r = pending.get(id);
                if (r == null) {
                    return;
                }
                if (r.opened && mercury instanceof Activity) {
                    ((Activity) mercury).moveTaskToBack(true);
                }
                settle(r, error.isEmpty() ? null : error, tncPort);
            }
        });
    }

    // Takes Mercury off the recent apps, just before its process ends after
    // a STOP.  (Android would otherwise offer to open it again.)
    public static void closeTasks(Context ctx) {
        try {
            for (ActivityManager.AppTask t : ctx.getSystemService(ActivityManager.class).getAppTasks()) {
                t.finishAndRemoveTask();
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "ControlActivity: " + e);
        }
    }
}
