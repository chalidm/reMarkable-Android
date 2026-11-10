// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.content.SharedPreferences;
import org.json.JSONObject;

/**
 * Persists the dynamic-mode tuning the user configures, in the same
 * app-friendly units the host RPC uses (milliseconds, pixels, percent, and 0/1
 * flags). The host keeps its live copy in a volatile /run file, so these saved
 * values are what re-arm the display and sleep daemons after a reboot (see
 * DisplayModeService).
 */
final class TuningStore {
    private static final String PREFS = "eink_tuning";

    static final String KEEP_WIFI_AWAKE_DURING_SLEEP = "keepWifiAwakeDuringSleep";
    static final String FINGER_FEEDBACK_ENABLED = "fingerFeedbackEnabled";
    static final String GESTURE_ENABLED = "gestureEnabled";
    static final String GESTURE_HOLD_MS = "gestureHoldMs";
    static final String GESTURE_SLIDE_PX = "gestureSlidePx";
    static final String ANIMATION_DETECT_ENABLED = "animationDetectEnabled";
    static final String ANIMATION_AREA_PERCENT = "animationAreaPercent";
    static final String UPDATE_DELAY_ENABLED = "updateDelayEnabled";
    static final String UPDATE_DELAY_MS = "updateDelayMs";
    static final String AUTO_REFRESH_ENABLED = "autoRefreshEnabled";
    static final String AUTO_REFRESH_SECONDS = "autoRefreshSeconds";
    static final String REFRESH_AFTER_TAPS = "refreshAfterTaps";

    // Hold defaults to 0 so an ordinary scroll arms the quick mode straight
    // away; a longer hold turns it into a deliberate press-then-drag gesture.
    static final int DEFAULT_HOLD_MS = 0;
    static final int DEFAULT_SLIDE_PX = 80;
    static final int DEFAULT_AREA_PERCENT = 50;
    static final int DEFAULT_DELAY_MS = 0;
    static final int DEFAULT_AUTO_REFRESH_SECONDS = 30;
    static final int DEFAULT_REFRESH_AFTER_TAPS = 0;
    static final int DEFAULT_ENABLED_REFRESH_AFTER_TAPS = 10;

    private final SharedPreferences prefs;

    TuningStore(Context context) {
        prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    boolean getBool(String key) { return getBool(key, false); }
    boolean getBool(String key, boolean fallback) { return prefs.getBoolean(key, fallback); }
    int getInt(String key, int fallback) { return prefs.getInt(key, fallback); }

    void putBool(String key, boolean value) { prefs.edit().putBoolean(key, value).apply(); }
    void putInt(String key, int value) { prefs.edit().putInt(key, value).apply(); }

    void registerListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.registerOnSharedPreferenceChangeListener(listener);
    }

    void unregisterListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.unregisterOnSharedPreferenceChangeListener(listener);
    }

    /** The saved tuning as host-RPC params for eink.setTuning. */
    JSONObject toParams() {
        final JSONObject params = new JSONObject();
        try {
            // Battery-saving default on both Paper Pro variants. The host
            // remembers and restores an enabled radio; an already-disabled
            // radio remains disabled across standby and wake.
            params.put(KEEP_WIFI_AWAKE_DURING_SLEEP,
                    getBool(KEEP_WIFI_AWAKE_DURING_SLEEP, false) ? 1 : 0);
            params.put(FINGER_FEEDBACK_ENABLED,
                    getBool(FINGER_FEEDBACK_ENABLED) ? 1 : 0);
            params.put(GESTURE_ENABLED, getBool(GESTURE_ENABLED) ? 1 : 0);
            params.put(GESTURE_HOLD_MS, getInt(GESTURE_HOLD_MS, DEFAULT_HOLD_MS));
            params.put(GESTURE_SLIDE_PX, getInt(GESTURE_SLIDE_PX, DEFAULT_SLIDE_PX));
            params.put(ANIMATION_DETECT_ENABLED, getBool(ANIMATION_DETECT_ENABLED) ? 1 : 0);
            params.put(ANIMATION_AREA_PERCENT, getInt(ANIMATION_AREA_PERCENT, DEFAULT_AREA_PERCENT));
            params.put(UPDATE_DELAY_ENABLED, getBool(UPDATE_DELAY_ENABLED) ? 1 : 0);
            params.put(UPDATE_DELAY_MS, getInt(UPDATE_DELAY_MS, DEFAULT_DELAY_MS));
            // Auto-refresh is on unless the user turns it off.
            params.put(AUTO_REFRESH_ENABLED, getBool(AUTO_REFRESH_ENABLED, true) ? 1 : 0);
            params.put(AUTO_REFRESH_SECONDS,
                    getInt(AUTO_REFRESH_SECONDS, DEFAULT_AUTO_REFRESH_SECONDS));
            params.put(REFRESH_AFTER_TAPS,
                    getInt(REFRESH_AFTER_TAPS, DEFAULT_REFRESH_AFTER_TAPS));
        } catch (Exception ignored) {
            // A malformed key cannot happen with constant keys; keep defaults.
        }
        return params;
    }
}
