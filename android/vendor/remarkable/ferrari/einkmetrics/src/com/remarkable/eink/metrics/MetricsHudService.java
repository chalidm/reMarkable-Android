// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.metrics;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

import org.json.JSONObject;

/** Compact opt-in overlay; it never starts at boot and stops on screen-off. */
public final class MetricsHudService extends Service {
    static final String ACTION_SHOW = "com.remarkable.eink.metrics.action.SHOW";
    private static final String ACTION_STOP = "com.remarkable.eink.metrics.action.STOP";
    private static final String TAG = "EinkMetrics";
    private static final String CHANNEL = "eink_metrics_hud";
    private static final int NOTIFICATION_ID = 86;
    private static final long POLL_MS = 1_000L;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService io = Executors.newSingleThreadExecutor();
    private final AtomicBoolean requestRunning = new AtomicBoolean(false);
    private WindowManager windows;
    private View overlay;
    private TextView metricsText;
    private TextView pauseButton;
    private MetricsSnapshot current;
    private MetricsSnapshot previous;
    private MetricsSnapshot baseline;
    private boolean paused;
    private boolean receiverRegistered;

    private final BroadcastReceiver screenReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            if (Intent.ACTION_SCREEN_OFF.equals(intent.getAction())) stopHud();
        }
    };

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (overlay == null || paused) return;
            if (!requestRunning.compareAndSet(false, true)) {
                main.postDelayed(this, POLL_MS);
                return;
            }
            io.execute(() -> {
                final JSONObject raw = HostControl.getMetrics();
                final MetricsSnapshot next = raw == null ? null : new MetricsSnapshot(raw);
                main.post(() -> {
                    requestRunning.set(false);
                    if (overlay == null) return;
                    if (next == null) {
                        metricsText.setText("E-INK METRICS\nHost metrics unavailable");
                    } else {
                        previous = current;
                        current = next;
                        if (baseline == null) baseline = next;
                        final String value = next.compact(baseline, previous, paused);
                        if (!value.contentEquals(metricsText.getText())) metricsText.setText(value);
                    }
                    if (!paused) main.postDelayed(poll, POLL_MS);
                });
            });
        }
    };

    @Override public void onCreate() {
        super.onCreate();
        final NotificationManager manager = getSystemService(NotificationManager.class);
        final NotificationChannel channel = new NotificationChannel(
                CHANNEL, getString(R.string.hud_channel), NotificationManager.IMPORTANCE_LOW);
        channel.setSound(null, null);
        channel.enableVibration(false);
        manager.createNotificationChannel(channel);
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        final String action = intent == null ? null : intent.getAction();
        startForeground(NOTIFICATION_ID, notification());
        if (ACTION_STOP.equals(action)) {
            stopHud();
            return START_NOT_STICKY;
        }
        if (overlay == null) showHud();
        return START_NOT_STICKY;
    }

    @Override public IBinder onBind(Intent intent) {
        return null;
    }

    @Override public void onDestroy() {
        main.removeCallbacks(poll);
        if (overlay != null && windows != null) {
            try { windows.removeView(overlay); } catch (RuntimeException ignored) {}
        }
        overlay = null;
        windows = null;
        if (receiverRegistered) {
            try { unregisterReceiver(screenReceiver); } catch (RuntimeException ignored) {}
            receiverRegistered = false;
        }
        io.shutdownNow();
        stopForeground(STOP_FOREGROUND_REMOVE);
        super.onDestroy();
    }

    private void showHud() {
        if (!Settings.canDrawOverlays(this)) {
            Log.w(TAG, "system overlay permission unavailable");
            stopSelf();
            return;
        }
        final android.hardware.display.DisplayManager displays =
                getSystemService(android.hardware.display.DisplayManager.class);
        final Display display = displays == null ? null : displays.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) {
            stopSelf();
            return;
        }
        final Context windowContext;
        try {
            windowContext = createDisplayContext(display).createWindowContext(
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null);
        } catch (Throwable error) {
            Log.w(TAG, "could not create overlay context", error);
            stopSelf();
            return;
        }
        windows = windowContext.getSystemService(WindowManager.class);
        if (windows == null) {
            stopSelf();
            return;
        }

        final LinearLayout root = new LinearLayout(windowContext);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(14), dp(12), dp(14), dp(10));
        root.setBackground(MetricsActivity.border(Color.WHITE, dp(2), 0));

        metricsText = new TextView(windowContext);
        metricsText.setText("E-INK METRICS\nConnecting…");
        metricsText.setTextColor(Color.BLACK);
        metricsText.setTextSize(14);
        metricsText.setTypeface(Typeface.MONOSPACE);
        metricsText.setLineSpacing(0f, 1.08f);
        root.addView(metricsText, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        final LinearLayout actions = new LinearLayout(windowContext);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        actions.setPadding(0, dp(8), 0, 0);
        actions.addView(action(windowContext, "BASELINE", view -> {
            if (current != null) {
                baseline = current;
                previous = current;
                metricsText.setText(current.compact(baseline, previous, paused));
            }
        }));
        pauseButton = action(windowContext, "PAUSE", view -> togglePause());
        actions.addView(pauseButton);
        actions.addView(action(windowContext, "OPEN", view -> {
            startActivity(new Intent(this, MetricsActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                            | Intent.FLAG_ACTIVITY_CLEAR_TOP));
            stopHud();
        }));
        actions.addView(action(windowContext, "×", view -> stopHud()));
        root.addView(actions, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(48)));

        final WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                dp(430), ViewGroup.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL,
                PixelFormat.OPAQUE);
        params.gravity = Gravity.TOP | Gravity.END;
        params.y = dp(70);
        params.setFitInsetsTypes(WindowInsets.Type.systemBars()
                | WindowInsets.Type.displayCutout());
        params.setTitle("E-Ink metrics HUD");
        try {
            windows.addView(root, params);
        } catch (Throwable error) {
            Log.w(TAG, "could not add metrics HUD", error);
            stopSelf();
            return;
        }
        overlay = root;
        registerReceiver(screenReceiver, new IntentFilter(Intent.ACTION_SCREEN_OFF));
        receiverRegistered = true;
        main.post(poll);
    }

    private TextView action(Context context, String label, View.OnClickListener listener) {
        final TextView view = new TextView(context);
        view.setText(label);
        view.setTextColor(Color.BLACK);
        view.setTextSize(12);
        view.setTypeface(Typeface.DEFAULT_BOLD);
        view.setGravity(Gravity.CENTER);
        view.setMinWidth(dp(label.length() <= 1 ? 42 : 84));
        view.setPadding(dp(8), 0, dp(8), 0);
        view.setBackground(MetricsActivity.border(Color.WHITE, dp(2), 0));
        view.setOnClickListener(listener);
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT);
        params.setMarginStart(dp(5));
        view.setLayoutParams(params);
        return view;
    }

    private void togglePause() {
        paused = !paused;
        pauseButton.setText(paused ? "RESUME" : "PAUSE");
        main.removeCallbacks(poll);
        if (current != null) metricsText.setText(current.compact(baseline, previous, paused));
        if (!paused) main.post(poll);
    }

    private void stopHud() {
        main.removeCallbacks(poll);
        stopSelf();
    }

    private Notification notification() {
        final PendingIntent open = PendingIntent.getActivity(this, 0,
                new Intent(this, MetricsActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        final PendingIntent stop = PendingIntent.getService(this, 1,
                new Intent(this, MetricsHudService.class).setAction(ACTION_STOP),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_eink_metrics)
                .setContentTitle(getString(R.string.app_label))
                .setContentText(getString(R.string.hud_notification))
                .setContentIntent(open)
                .setOngoing(true)
                .addAction(new Notification.Action.Builder(null, "STOP", stop).build())
                .build();
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
