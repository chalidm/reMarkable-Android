// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Intent;
import android.os.Bundle;
import android.provider.Settings;
import android.util.Log;
import android.view.View;
import android.widget.Button;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import org.json.JSONObject;

/**
 * Device-wide behaviour only: touch feedback, the quick-scroll gesture, the
 * standby Wi-Fi policy, background-app budget and frontlight, plus a way to
 * the standby screen.
 * Everything per-app - waveform, refresh, pen and colour, and their defaults -
 * lives in E-Ink Center's detail pane under "All apps".
 *
 * Gesture values are the source of truth in {@link TuningStore} (they survive
 * reboot and are re-pushed by {@link DisplayModeService}); every change is
 * also sent live to the host. All host RPC runs on a single background
 * thread; results are posted back to the UI thread.
 */
public final class EinkSettingsActivity extends Activity {
    private static final String TAG = "EinkCenter";
    private static final int REQUEST_CLOCK_APP = 1001;
    private static final int REQUEST_CALENDAR_APP = 1002;

    private static final int[] HOLD_MILLISECONDS = {0, 100, 250, 500, 1000};
    private static final int[] SLIDE_PIXELS = {20, 40, 80, 160, 320};

    private TuningStore tuning;
    private AppRetentionStore appRetention;
    private HomeShortcutStore homeShortcuts;
    private final ExecutorService io = Executors.newSingleThreadExecutor();

    private SegmentedControl gestureHold;
    private SegmentedControl gestureSlide;
    private Button homeClockApp;
    private Button homeClockDefault;
    private Button homeCalendarApp;
    private Button homeCalendarDefault;
    private int frontlightMax = 2047;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_eink_settings);
        tuning = new TuningStore(this);
        appRetention = new AppRetentionStore(this);
        homeShortcuts = new HomeShortcutStore(this);

        findViewById(R.id.settings_back).setOnClickListener(view -> finish());
        findViewById(R.id.open_standby).setOnClickListener(view ->
                startActivity(new Intent(this, StandbyActivity.class)));

        bindSwitch(R.id.keep_wifi_awake_during_sleep,
                TuningStore.KEEP_WIFI_AWAKE_DURING_SLEEP, false, null);
        bindSwitch(R.id.finger_feedback, TuningStore.FINGER_FEEDBACK_ENABLED, false, null);
        gestureHold = findViewById(R.id.gesture_hold);
        gestureSlide = findViewById(R.id.gesture_slide);
        bindSwitch(R.id.gesture_enabled, TuningStore.GESTURE_ENABLED, false,
                this::updateGestureAvailability);
        bindSegments(gestureHold, TuningStore.GESTURE_HOLD_MS, TuningStore.DEFAULT_HOLD_MS,
                HOLD_MILLISECONDS);
        bindSegments(gestureSlide, TuningStore.GESTURE_SLIDE_PX, TuningStore.DEFAULT_SLIDE_PX,
                SLIDE_PIXELS);
        updateGestureAvailability(tuning.getBool(TuningStore.GESTURE_ENABLED, false));

        setupBackgroundAppLimit();
        setupHomeShortcuts();
        setupBrightness();
    }

    @Override protected void onResume() {
        super.onResume();
        refreshHomeShortcutControls();
    }

    @Override protected void onDestroy() {
        io.shutdown();
        super.onDestroy();
    }

    private interface BooleanAction { void accept(boolean value); }

    private void bindSwitch(int id, String key, boolean fallback, BooleanAction after) {
        final SegmentedControl control = findViewById(id);
        control.setOptions(new CharSequence[] {getString(R.string.off), getString(R.string.on)},
                new int[] {0, 1});
        control.setValue(tuning.getBool(key, fallback) ? 1 : 0);
        control.setOnValueChanged(value -> {
            tuning.putBool(key, value != 0);
            pushTuning();
            if (after != null) after.accept(value != 0);
        });
    }

    private void bindSegments(SegmentedControl control, String key, int fallback,
            int[] values) {
        final CharSequence[] labels = new CharSequence[values.length];
        for (int index = 0; index < values.length; ++index)
            labels[index] = String.valueOf(values[index]);
        control.setOptions(labels, values);
        control.setValue(tuning.getInt(key, fallback));
        control.setOnValueChanged(value -> {
            tuning.putInt(key, value);
            pushTuning();
        });
    }

    private void updateGestureAvailability(boolean enabled) {
        final CharSequence reason = enabled ? null : getString(R.string.gesture_off_notice);
        gestureHold.setUnavailable(reason);
        gestureSlide.setUnavailable(reason);
    }

    /** A strict global budget, separate from display tuning. Zero means the
     * outgoing user app is force-stopped as soon as another real app or Home
     * becomes foreground; larger values retain that many apps in MRU order. */
    private void setupBackgroundAppLimit() {
        final SegmentedControl control = findViewById(R.id.background_app_limit);
        control.setOptions(new CharSequence[] {
                getString(R.string.background_apps_none), "1", "2", "3"},
                new int[] {0, 1, 2, 3});
        control.setValue(appRetention.backgroundAppLimit());
        control.setOnValueChanged(appRetention::setBackgroundAppLimit);
    }

    private void setupHomeShortcuts() {
        homeClockApp = findViewById(R.id.home_clock_app);
        homeClockDefault = findViewById(R.id.home_clock_default);
        homeCalendarApp = findViewById(R.id.home_calendar_app);
        homeCalendarDefault = findViewById(R.id.home_calendar_default);

        homeClockApp.setOnClickListener(view -> openAppPicker(
                REQUEST_CLOCK_APP, R.string.choose_clock_app));
        homeCalendarApp.setOnClickListener(view -> openAppPicker(
                REQUEST_CALENDAR_APP, R.string.choose_calendar_app));
        homeClockDefault.setOnClickListener(view -> resetHomeShortcut(
                HomeShortcutStore.CLOCK_SETTING));
        homeCalendarDefault.setOnClickListener(view -> resetHomeShortcut(
                HomeShortcutStore.CALENDAR_SETTING));
        refreshHomeShortcutControls();
    }

    private void openAppPicker(int requestCode, int title) {
        final Intent picker = new Intent(Intent.ACTION_PICK_ACTIVITY)
                .putExtra(Intent.EXTRA_INTENT, HomeShortcutStore.launcherQuery())
                .putExtra(Intent.EXTRA_TITLE, getString(title));
        try {
            startActivityForResult(picker, requestCode);
        } catch (ActivityNotFoundException unavailable) {
            Toast.makeText(this, R.string.app_picker_unavailable, Toast.LENGTH_SHORT).show();
        }
    }

    @Override protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (resultCode != RESULT_OK || data == null) return;
        final ComponentName selected = data.getComponent();
        final String key;
        final ComponentName fallback;
        if (requestCode == REQUEST_CLOCK_APP) {
            key = HomeShortcutStore.CLOCK_SETTING;
            fallback = HomeShortcutStore.DEFAULT_CLOCK;
        } else if (requestCode == REQUEST_CALENDAR_APP) {
            key = HomeShortcutStore.CALENDAR_SETTING;
            fallback = HomeShortcutStore.DEFAULT_CALENDAR;
        } else {
            return;
        }
        if (!homeShortcuts.set(key, selected, fallback)) {
            Toast.makeText(this, R.string.home_shortcut_save_failed, Toast.LENGTH_SHORT).show();
        }
        refreshHomeShortcutControls();
    }

    private void resetHomeShortcut(String key) {
        if (!homeShortcuts.reset(key)) {
            Toast.makeText(this, R.string.home_shortcut_save_failed, Toast.LENGTH_SHORT).show();
        }
        refreshHomeShortcutControls();
    }

    private void refreshHomeShortcutControls() {
        if (homeShortcuts == null || homeClockApp == null || homeCalendarApp == null) return;
        bindHomeShortcut(homeClockApp, homeClockDefault, HomeShortcutStore.CLOCK_SETTING,
                HomeShortcutStore.DEFAULT_CLOCK, R.string.default_clock_app);
        bindHomeShortcut(homeCalendarApp, homeCalendarDefault,
                HomeShortcutStore.CALENDAR_SETTING, HomeShortcutStore.DEFAULT_CALENDAR,
                R.string.default_calendar_app);
    }

    private void bindHomeShortcut(Button choice, Button reset, String key,
            ComponentName fallback, int fallbackLabel) {
        final boolean custom = homeShortcuts.hasCustom(key, fallback);
        final CharSequence label = homeShortcuts.label(
                homeShortcuts.selected(key, fallback), getString(fallbackLabel));
        choice.setText(custom ? label : getString(R.string.home_shortcut_default_fmt, label));
        reset.setVisibility(custom ? View.VISIBLE : View.GONE);
    }

    /** Send the whole tuning to the host; it merges and persists it in /run. */
    private void pushTuning() {
        final JSONObject params = tuning.toParams();
        io.execute(() -> {
            if (!HostControl.setTuning(params)) Log.w(TAG, "host rejected tuning update");
        });
    }

    // --- Frontlight ----------------------------------------------------------
    // The one control that stays a slider: the lamp is not the panel, so a
    // drag costs no repaint beyond the label.

    private void setupBrightness() {
        final SeekBar slider = findViewById(R.id.brightness);
        final TextView label = findViewById(R.id.brightness_label);
        label.setText(getString(R.string.brightness_fmt, 0));
        slider.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int percent, boolean fromUser) {
                label.setText(getString(R.string.brightness_fmt, percent));
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {
                applyBrightness(bar.getProgress());
            }
        });
        // Load the live level from the host.
        io.execute(() -> {
            final JSONObject result = HostControl.getBrightness();
            runOnUiThread(() -> {
                if (result == null) {
                    label.setText(R.string.brightness_unavailable);
                    slider.setEnabled(false);
                    return;
                }
                frontlightMax = Math.max(1, result.optInt("max", frontlightMax));
                final int value = result.optInt("value", 0);
                final int percent = Math.round(value * 100f / frontlightMax);
                slider.setProgress(Math.max(0, Math.min(100, percent)));
                label.setText(getString(R.string.brightness_fmt, percent));
            });
        });
    }

    private void applyBrightness(int percent) {
        final int clamped = Math.max(0, Math.min(100, percent));
        final int level = Math.round(clamped / 100f * frontlightMax);
        // Keep the platform brightness setting in sync so the native slider and
        // Quick Settings reflect the same value; the host is the real backlight.
        try {
            Settings.System.putInt(getContentResolver(),
                    Settings.System.SCREEN_BRIGHTNESS_MODE,
                    Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
            Settings.System.putInt(getContentResolver(), Settings.System.SCREEN_BRIGHTNESS,
                    Math.max(1, Math.round(clamped / 100f * 255f)));
        } catch (Exception error) {
            Log.w(TAG, "cannot mirror brightness to settings: " + error.getMessage());
        }
        io.execute(() -> {
            if (!HostControl.setBrightness(level)) Log.w(TAG, "host rejected brightness");
        });
    }
}
