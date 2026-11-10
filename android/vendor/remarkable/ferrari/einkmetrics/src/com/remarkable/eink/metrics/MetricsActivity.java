// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.metrics;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

import org.json.JSONObject;

/** Full display-metrics dashboard with a user-controlled measurement baseline. */
public final class MetricsActivity extends Activity {
    private static final long POLL_MS = 1_000L;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService io = Executors.newSingleThreadExecutor();
    private final AtomicBoolean requestRunning = new AtomicBoolean(false);

    private TextView connection;
    private TextView dashboard;
    private Button pauseButton;
    private MetricsSnapshot current;
    private MetricsSnapshot previous;
    private MetricsSnapshot baseline;
    private boolean visible;
    private boolean paused;
    private boolean receiverRegistered;

    private final BroadcastReceiver screenReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            if (Intent.ACTION_SCREEN_OFF.equals(intent.getAction())) {
                main.removeCallbacks(poll);
            } else if (Intent.ACTION_SCREEN_ON.equals(intent.getAction())) {
                scheduleNow();
            }
        }
    };

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (!visible || paused || !isInteractive()) return;
            if (!requestRunning.compareAndSet(false, true)) {
                main.postDelayed(this, POLL_MS);
                return;
            }
            io.execute(() -> {
                final JSONObject raw = HostControl.getMetrics();
                final MetricsSnapshot next = raw == null ? null : new MetricsSnapshot(raw);
                main.post(() -> {
                    requestRunning.set(false);
                    if (!visible) return;
                    if (next == null) {
                        connection.setText("HOST METRICS UNAVAILABLE");
                    } else {
                        previous = current;
                        current = next;
                        if (baseline == null) baseline = next;
                        connection.setText("CONNECTED • 1 SECOND LIVE SAMPLE");
                        render();
                    }
                    if (!paused) main.postDelayed(poll, POLL_MS);
                });
            });
        }
    };

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().setStatusBarColor(Color.WHITE);
        getWindow().setNavigationBarColor(Color.WHITE);
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        setContentView(buildUi());
    }

    @Override protected void onStart() {
        super.onStart();
        visible = true;
        final IntentFilter screen = new IntentFilter(Intent.ACTION_SCREEN_OFF);
        screen.addAction(Intent.ACTION_SCREEN_ON);
        registerReceiver(screenReceiver, screen);
        receiverRegistered = true;
        scheduleNow();
    }

    @Override protected void onStop() {
        visible = false;
        main.removeCallbacks(poll);
        if (receiverRegistered) {
            unregisterReceiver(screenReceiver);
            receiverRegistered = false;
        }
        super.onStop();
    }

    @Override protected void onDestroy() {
        io.shutdownNow();
        super.onDestroy();
    }

    private View buildUi() {
        final LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setBackgroundColor(Color.WHITE);

        final LinearLayout heading = new LinearLayout(this);
        heading.setGravity(Gravity.CENTER_VERTICAL);
        heading.setPadding(dp(22), dp(10), dp(22), dp(10));
        final TextView title = text("E-INK METRICS", 25, true);
        heading.addView(title, new LinearLayout.LayoutParams(0, dp(66), 1f));
        connection = text("CONNECTING…", 13, true);
        connection.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        heading.addView(connection, new LinearLayout.LayoutParams(0, dp(66), 1f));
        page.addView(heading);
        page.addView(rule());

        final LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setPadding(dp(18), dp(10), dp(18), dp(10));
        final Button refresh = button("REFRESH NOW");
        refresh.setOnClickListener(view -> scheduleNow());
        actions.addView(refresh, weighted());
        final Button reset = button("SET BASELINE");
        reset.setOnClickListener(view -> {
            if (current != null) {
                baseline = current;
                previous = current;
                render();
            }
        });
        actions.addView(reset, weighted());
        pauseButton = button("PAUSE");
        pauseButton.setOnClickListener(view -> togglePause());
        actions.addView(pauseButton, weighted());
        final Button hud = button("SHOW HUD");
        hud.setOnClickListener(view -> showHud());
        actions.addView(hud, weighted());
        page.addView(actions, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(76)));
        page.addView(rule());

        final ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        dashboard = text("Waiting for displayd…", 17, false);
        dashboard.setTypeface(Typeface.MONOSPACE);
        dashboard.setTextIsSelectable(true);
        dashboard.setLineSpacing(0f, 1.12f);
        dashboard.setPadding(dp(24), dp(18), dp(24), dp(24));
        scroll.addView(dashboard, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        page.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        final TextView note = text(
                "The live view is diagnostic: its one-second text updates are themselves small "
                + "display frames. Pause or close it for uncontaminated performance and battery runs.",
                13, false);
        note.setPadding(dp(22), dp(8), dp(22), dp(12));
        page.addView(rule());
        page.addView(note, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return page;
    }

    private void togglePause() {
        paused = !paused;
        pauseButton.setText(paused ? "RESUME" : "PAUSE");
        main.removeCallbacks(poll);
        render();
        if (!paused) scheduleNow();
    }

    private void scheduleNow() {
        if (!visible || paused || !isInteractive()) return;
        main.removeCallbacks(poll);
        main.post(poll);
    }

    private void render() {
        if (current != null)
            dashboard.setText(current.dashboard(baseline, previous, paused));
    }

    private void showHud() {
        if (!Settings.canDrawOverlays(this)) {
            connection.setText("OVERLAY PERMISSION UNAVAILABLE");
            return;
        }
        final Intent intent = new Intent(this, MetricsHudService.class)
                .setAction(MetricsHudService.ACTION_SHOW);
        startForegroundService(intent);
        connection.setText("FLOATING HUD STARTED");
    }

    private boolean isInteractive() {
        final PowerManager power = getSystemService(PowerManager.class);
        return power == null || power.isInteractive();
    }

    private TextView text(String value, int sizeSp, boolean bold) {
        final TextView view = new TextView(this);
        view.setText(value);
        view.setTextColor(Color.BLACK);
        view.setTextSize(sizeSp);
        if (bold) view.setTypeface(Typeface.DEFAULT_BOLD);
        view.setGravity(Gravity.CENTER_VERTICAL);
        return view;
    }

    private Button button(String label) {
        final Button button = new Button(this);
        button.setText(label);
        button.setTextColor(Color.BLACK);
        button.setTextSize(14);
        button.setAllCaps(false);
        button.setBackground(border(Color.WHITE, dp(2), 0));
        final int pad = dp(8);
        button.setPadding(pad, 0, pad, 0);
        return button;
    }

    private LinearLayout.LayoutParams weighted() {
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1f);
        params.setMarginStart(dp(4));
        params.setMarginEnd(dp(4));
        return params;
    }

    private View rule() {
        final View rule = new View(this);
        rule.setBackgroundColor(Color.BLACK);
        rule.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(2)));
        return rule;
    }

    static GradientDrawable border(int fill, int width, int radius) {
        final GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(fill);
        drawable.setStroke(width, Color.BLACK);
        drawable.setCornerRadius(radius);
        return drawable;
    }

    int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
