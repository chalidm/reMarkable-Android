// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.content.SharedPreferences;

/** Per-package mode preferences, plus the default applied to any app without
 *  an explicit choice. */
final class ModeStore {
    private static final String PREFS = "eink_modes";
    private static final String DEFAULT_KEY = "__default__";

    private static final String AUTO_REFRESH_ENABLED_PREFIX = "auto-refresh-enabled:";
    private static final String AUTO_REFRESH_SECONDS_PREFIX = "auto-refresh-seconds:";
    private static final String UPDATE_DELAY_ENABLED_PREFIX = "update-delay-enabled:";
    private static final String UPDATE_DELAY_MS_PREFIX = "update-delay-ms:";
    private static final String ANIMATION_DETECT_ENABLED_PREFIX =
            "animation-detect-enabled:";
    private static final String ANIMATION_AREA_PERCENT_PREFIX =
            "animation-area-percent:";
    private static final String REFRESH_AFTER_TAPS_PREFIX = "refresh-after-taps:";
    private static final String MONO_FLATTEN_PREFIX = "mono-flatten:";
    private static final String MONO_FLATTEN_DEFAULT_KEY = "mono-flatten:__default__";
    private static final String READER_REFRESH_PAGES_PREFIX = "reader-refresh-pages:";
    private static final String READER_REFRESH_PAGES_DEFAULT_KEY =
            "reader-refresh-pages:__default__";

    private final SharedPreferences prefs;
    private final TuningStore tuning;

    ModeStore(Context context) {
        prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        tuning = new TuningStore(context);
    }

    DisplayMode defaultMode() {
        return DisplayMode.fromWire(prefs.getString(DEFAULT_KEY, DisplayMode.COLOR.wire));
    }

    DisplayMode modeFor(String packageName) {
        final String stored = prefs.getString(packageName, null);
        return stored == null ? defaultMode() : DisplayMode.fromWire(stored);
    }

    /** Returns the explicit choice for a package, or null when it inherits
     *  the default. */
    DisplayMode explicitModeFor(String packageName) {
        final String stored = prefs.getString(packageName, null);
        return stored == null ? null : DisplayMode.fromWire(stored);
    }

    void setMode(String packageName, DisplayMode mode) {
        if (mode == null) prefs.edit().remove(packageName).apply();
        else prefs.edit().putString(packageName, mode.wire).apply();
    }

    void setDefault(DisplayMode mode) {
        prefs.edit().putString(DEFAULT_KEY, mode.wire).apply();
    }

    void registerListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.registerOnSharedPreferenceChangeListener(listener);
    }

    void unregisterListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.unregisterOnSharedPreferenceChangeListener(listener);
    }

    // --- Universal low-latency ink -----------------------------------------
    // Width zero means off. A missing per-app value inherits the default, just
    // like waveform and palm rejection. The last nonzero width is retained so
    // the navbar toggle can turn an app back on without losing its profile.

    private static final String FAST_INK_PREFIX = "fast-ink:";
    private static final String FAST_INK_LAST_PREFIX = "fast-ink-last:";
    private static final String FAST_INK_DEFAULT_KEY = "fast-ink:__default__";
    private static final int FAST_INK_FALLBACK_WIDTH = 4;

    int defaultFastInkWidth() {
        return sanitizeFastInkWidth(prefs.getInt(FAST_INK_DEFAULT_KEY, 0));
    }

    void setDefaultFastInkWidth(int width) {
        prefs.edit().putInt(FAST_INK_DEFAULT_KEY, sanitizeFastInkWidth(width)).apply();
    }

    /** Explicit width, or null when the package inherits the default. */
    Integer explicitFastInkWidthFor(String packageName) {
        final String key = FAST_INK_PREFIX + packageName;
        if (!prefs.contains(key)) return null;
        return sanitizeFastInkWidth(prefs.getInt(key, 0));
    }

    int fastInkWidthFor(String packageName) {
        final Integer explicit = explicitFastInkWidthFor(packageName);
        return explicit == null ? defaultFastInkWidth() : explicit;
    }

    /** Pass null to return to the default. */
    void setFastInkWidth(String packageName, Integer width) {
        final String key = FAST_INK_PREFIX + packageName;
        if (width == null) {
            prefs.edit().remove(key).apply();
            return;
        }
        final int sanitized = sanitizeFastInkWidth(width);
        final SharedPreferences.Editor edit = prefs.edit().putInt(key, sanitized);
        if (sanitized > 0) edit.putInt(FAST_INK_LAST_PREFIX + packageName, sanitized);
        edit.apply();
    }

    boolean toggleFastInk(String packageName) {
        final int current = fastInkWidthFor(packageName);
        if (current > 0) {
            setFastInkWidth(packageName, 0);
            return false;
        }
        final int remembered = sanitizeFastInkWidth(prefs.getInt(
                FAST_INK_LAST_PREFIX + packageName, FAST_INK_FALLBACK_WIDTH));
        setFastInkWidth(packageName, remembered == 0 ? FAST_INK_FALLBACK_WIDTH : remembered);
        return true;
    }

    private static int sanitizeFastInkWidth(int width) {
        if (width <= 0) return 0;
        if (width <= 3) return 2;
        if (width <= 5) return 4;
        return 7;
    }

    // --- Per-app firmware palm rejection -----------------------------------
    // Off by default because it also discards light fingertip contacts; worth
    // turning back on for apps used with the pen, where a resting palm would
    // otherwise register as touch.

    private static final String PALM_PREFIX = "palm:";
    private static final String PALM_DEFAULT_KEY = "palm:__default__";

    boolean defaultPalmRejection() {
        return prefs.getBoolean(PALM_DEFAULT_KEY, false);
    }

    void setDefaultPalmRejection(boolean enabled) {
        prefs.edit().putBoolean(PALM_DEFAULT_KEY, enabled).apply();
    }

    /** Explicit per-app choice, or null when the app inherits the default. */
    Boolean explicitPalmRejectionFor(String packageName) {
        final String key = PALM_PREFIX + packageName;
        if (!prefs.contains(key)) return null;
        return prefs.getBoolean(key, false);
    }

    boolean palmRejectionFor(String packageName) {
        final Boolean explicit = explicitPalmRejectionFor(packageName);
        return explicit == null ? defaultPalmRejection() : explicit;
    }

    /** Pass null to clear the explicit choice and fall back to the default. */
    void setPalmRejection(String packageName, Boolean enabled) {
        final String key = PALM_PREFIX + packageName;
        if (enabled == null) prefs.edit().remove(key).apply();
        else prefs.edit().putBoolean(key, enabled).apply();
    }

    // --- Unified per-app profiles -----------------------------------------

    DisplayProfile defaultProfile() {
        final DisplayProfile value = new DisplayProfile();
        value.mode = defaultMode();
        value.autoRefreshEnabled = tuning.getBool(
                TuningStore.AUTO_REFRESH_ENABLED, true);
        value.autoRefreshSeconds = tuning.getInt(
                TuningStore.AUTO_REFRESH_SECONDS,
                TuningStore.DEFAULT_AUTO_REFRESH_SECONDS);
        value.updateDelayEnabled = tuning.getBool(
                TuningStore.UPDATE_DELAY_ENABLED, false);
        value.updateDelayMs = tuning.getInt(
                TuningStore.UPDATE_DELAY_MS, TuningStore.DEFAULT_DELAY_MS);
        value.animationDetectEnabled = tuning.getBool(
                TuningStore.ANIMATION_DETECT_ENABLED, false);
        value.animationAreaPercent = tuning.getInt(
                TuningStore.ANIMATION_AREA_PERCENT,
                TuningStore.DEFAULT_AREA_PERCENT);
        value.refreshAfterTaps = tuning.getInt(
                TuningStore.REFRESH_AFTER_TAPS,
                TuningStore.DEFAULT_REFRESH_AFTER_TAPS);
        value.monoFlatten = prefs.getBoolean(MONO_FLATTEN_DEFAULT_KEY, false);
        value.readerRefreshPages = prefs.getInt(READER_REFRESH_PAGES_DEFAULT_KEY, 0);
        value.fastInkWidth = defaultFastInkWidth();
        value.palmRejection = defaultPalmRejection();
        return value.sanitize();
    }

    /** Effective profile. Legacy field-by-field overrides keep working; any
     * absent field inherits from the current default. */
    DisplayProfile profileFor(String packageName) {
        final DisplayProfile value = defaultProfile();
        if (packageName == null || packageName.isEmpty()) return value;
        final DisplayMode explicitMode = explicitModeFor(packageName);
        if (explicitMode != null) value.mode = explicitMode;
        final Integer explicitInk = explicitFastInkWidthFor(packageName);
        if (explicitInk != null) value.fastInkWidth = explicitInk;
        final Boolean explicitPalm = explicitPalmRejectionFor(packageName);
        if (explicitPalm != null) value.palmRejection = explicitPalm;
        final String autoEnabled = AUTO_REFRESH_ENABLED_PREFIX + packageName;
        if (prefs.contains(autoEnabled))
            value.autoRefreshEnabled = prefs.getBoolean(autoEnabled, value.autoRefreshEnabled);
        final String autoSeconds = AUTO_REFRESH_SECONDS_PREFIX + packageName;
        if (prefs.contains(autoSeconds))
            value.autoRefreshSeconds = prefs.getInt(autoSeconds, value.autoRefreshSeconds);
        final String delayEnabled = UPDATE_DELAY_ENABLED_PREFIX + packageName;
        if (prefs.contains(delayEnabled))
            value.updateDelayEnabled = prefs.getBoolean(
                    delayEnabled, value.updateDelayEnabled);
        final String delayMs = UPDATE_DELAY_MS_PREFIX + packageName;
        if (prefs.contains(delayMs))
            value.updateDelayMs = prefs.getInt(delayMs, value.updateDelayMs);
        final String animationEnabled = ANIMATION_DETECT_ENABLED_PREFIX + packageName;
        if (prefs.contains(animationEnabled))
            value.animationDetectEnabled = prefs.getBoolean(
                    animationEnabled, value.animationDetectEnabled);
        final String animationArea = ANIMATION_AREA_PERCENT_PREFIX + packageName;
        if (prefs.contains(animationArea))
            value.animationAreaPercent = prefs.getInt(
                    animationArea, value.animationAreaPercent);
        final String refreshTaps = REFRESH_AFTER_TAPS_PREFIX + packageName;
        if (prefs.contains(refreshTaps))
            value.refreshAfterTaps = prefs.getInt(
                    refreshTaps, value.refreshAfterTaps);
        final String flatten = MONO_FLATTEN_PREFIX + packageName;
        if (prefs.contains(flatten))
            value.monoFlatten = prefs.getBoolean(flatten, value.monoFlatten);
        final String readerPages = READER_REFRESH_PAGES_PREFIX + packageName;
        if (prefs.contains(readerPages))
            value.readerRefreshPages = prefs.getInt(
                    readerPages, value.readerRefreshPages);
        return value.sanitize();
    }

    boolean hasExplicitProfile(String packageName) {
        if (packageName == null || packageName.isEmpty()) return false;
        return prefs.contains(packageName)
                || prefs.contains(FAST_INK_PREFIX + packageName)
                || prefs.contains(PALM_PREFIX + packageName)
                || prefs.contains(AUTO_REFRESH_ENABLED_PREFIX + packageName)
                || prefs.contains(AUTO_REFRESH_SECONDS_PREFIX + packageName)
                || prefs.contains(UPDATE_DELAY_ENABLED_PREFIX + packageName)
                || prefs.contains(UPDATE_DELAY_MS_PREFIX + packageName)
                || prefs.contains(ANIMATION_DETECT_ENABLED_PREFIX + packageName)
                || prefs.contains(ANIMATION_AREA_PERCENT_PREFIX + packageName)
                || prefs.contains(REFRESH_AFTER_TAPS_PREFIX + packageName)
                || prefs.contains(MONO_FLATTEN_PREFIX + packageName)
                || prefs.contains(READER_REFRESH_PAGES_PREFIX + packageName);
    }

    /** Save a complete explicit profile in one preference transaction. */
    void setProfile(String packageName, DisplayProfile input) {
        if (packageName == null || packageName.isEmpty()) {
            setDefaultProfile(input);
            return;
        }
        final DisplayProfile value = input.copy().sanitize();
        final SharedPreferences.Editor edit = prefs.edit()
                .putString(packageName, value.mode.wire)
                .putBoolean(AUTO_REFRESH_ENABLED_PREFIX + packageName,
                        value.autoRefreshEnabled)
                .putInt(AUTO_REFRESH_SECONDS_PREFIX + packageName,
                        value.autoRefreshSeconds)
                .putBoolean(UPDATE_DELAY_ENABLED_PREFIX + packageName,
                        value.updateDelayEnabled)
                .putInt(UPDATE_DELAY_MS_PREFIX + packageName,
                        value.updateDelayMs)
                .putBoolean(ANIMATION_DETECT_ENABLED_PREFIX + packageName,
                        value.animationDetectEnabled)
                .putInt(ANIMATION_AREA_PERCENT_PREFIX + packageName,
                        value.animationAreaPercent)
                .putInt(REFRESH_AFTER_TAPS_PREFIX + packageName,
                        value.refreshAfterTaps)
                .putBoolean(MONO_FLATTEN_PREFIX + packageName, value.monoFlatten)
                .putInt(READER_REFRESH_PAGES_PREFIX + packageName,
                        value.readerRefreshPages)
                .putInt(FAST_INK_PREFIX + packageName, value.fastInkWidth)
                .putBoolean(PALM_PREFIX + packageName, value.palmRejection);
        if (value.fastInkWidth > 0)
            edit.putInt(FAST_INK_LAST_PREFIX + packageName, value.fastInkWidth);
        edit.apply();
    }

    void setDefaultProfile(DisplayProfile input) {
        final DisplayProfile value = input.copy().sanitize();
        prefs.edit()
                .putString(DEFAULT_KEY, value.mode.wire)
                .putBoolean(MONO_FLATTEN_DEFAULT_KEY, value.monoFlatten)
                .putInt(READER_REFRESH_PAGES_DEFAULT_KEY, value.readerRefreshPages)
                .putInt(FAST_INK_DEFAULT_KEY, value.fastInkWidth)
                .putBoolean(PALM_DEFAULT_KEY, value.palmRejection)
                .apply();
        tuning.putBool(TuningStore.AUTO_REFRESH_ENABLED, value.autoRefreshEnabled);
        tuning.putInt(TuningStore.AUTO_REFRESH_SECONDS, value.autoRefreshSeconds);
        tuning.putBool(TuningStore.UPDATE_DELAY_ENABLED, value.updateDelayEnabled);
        tuning.putInt(TuningStore.UPDATE_DELAY_MS, value.updateDelayMs);
        tuning.putBool(TuningStore.ANIMATION_DETECT_ENABLED,
                value.animationDetectEnabled);
        tuning.putInt(TuningStore.ANIMATION_AREA_PERCENT,
                value.animationAreaPercent);
        tuning.putInt(TuningStore.REFRESH_AFTER_TAPS, value.refreshAfterTaps);
    }

    /** Restore field-by-field inheritance without disturbing the remembered
     * non-zero fast-ink width used by the navbar toggle. */
    void clearProfile(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        prefs.edit()
                .remove(packageName)
                .remove(FAST_INK_PREFIX + packageName)
                .remove(PALM_PREFIX + packageName)
                .remove(AUTO_REFRESH_ENABLED_PREFIX + packageName)
                .remove(AUTO_REFRESH_SECONDS_PREFIX + packageName)
                .remove(UPDATE_DELAY_ENABLED_PREFIX + packageName)
                .remove(UPDATE_DELAY_MS_PREFIX + packageName)
                .remove(ANIMATION_DETECT_ENABLED_PREFIX + packageName)
                .remove(ANIMATION_AREA_PERCENT_PREFIX + packageName)
                .remove(REFRESH_AFTER_TAPS_PREFIX + packageName)
                .remove(MONO_FLATTEN_PREFIX + packageName)
                .remove(READER_REFRESH_PAGES_PREFIX + packageName)
                .apply();
    }

    /** Whether the quick sheet's Refresh tab owns any values for this app:
     * idle, tap-count and page-turn cleanup, animation detection and the
     * post-tap hold. Render mode, colour and pen profile fields are
     * deliberately outside this group. */
    boolean hasExplicitAppBehavior(String packageName) {
        if (packageName == null || packageName.isEmpty()) return false;
        return prefs.contains(AUTO_REFRESH_ENABLED_PREFIX + packageName)
                || prefs.contains(AUTO_REFRESH_SECONDS_PREFIX + packageName)
                || prefs.contains(UPDATE_DELAY_ENABLED_PREFIX + packageName)
                || prefs.contains(UPDATE_DELAY_MS_PREFIX + packageName)
                || prefs.contains(ANIMATION_DETECT_ENABLED_PREFIX + packageName)
                || prefs.contains(ANIMATION_AREA_PERCENT_PREFIX + packageName)
                || prefs.contains(REFRESH_AFTER_TAPS_PREFIX + packageName)
                || prefs.contains(READER_REFRESH_PAGES_PREFIX + packageName);
    }

    /** Save just the values exposed by the quick overlay's app tab. */
    void setAppBehavior(String packageName, DisplayProfile input) {
        if (packageName == null || packageName.isEmpty()) return;
        final DisplayProfile value = input.copy().sanitize();
        prefs.edit()
                .putBoolean(AUTO_REFRESH_ENABLED_PREFIX + packageName,
                        value.autoRefreshEnabled)
                .putInt(AUTO_REFRESH_SECONDS_PREFIX + packageName,
                        value.autoRefreshSeconds)
                .putBoolean(UPDATE_DELAY_ENABLED_PREFIX + packageName,
                        value.updateDelayEnabled)
                .putInt(UPDATE_DELAY_MS_PREFIX + packageName,
                        value.updateDelayMs)
                .putBoolean(ANIMATION_DETECT_ENABLED_PREFIX + packageName,
                        value.animationDetectEnabled)
                .putInt(ANIMATION_AREA_PERCENT_PREFIX + packageName,
                        value.animationAreaPercent)
                .putInt(REFRESH_AFTER_TAPS_PREFIX + packageName,
                        value.refreshAfterTaps)
                .putInt(READER_REFRESH_PAGES_PREFIX + packageName,
                        value.readerRefreshPages)
                .apply();
    }

    /** Restore inheritance of the refresh group without touching any other
     * part of this app's profile. */
    void clearAppBehavior(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        prefs.edit()
                .remove(AUTO_REFRESH_ENABLED_PREFIX + packageName)
                .remove(AUTO_REFRESH_SECONDS_PREFIX + packageName)
                .remove(UPDATE_DELAY_ENABLED_PREFIX + packageName)
                .remove(UPDATE_DELAY_MS_PREFIX + packageName)
                .remove(ANIMATION_DETECT_ENABLED_PREFIX + packageName)
                .remove(ANIMATION_AREA_PERCENT_PREFIX + packageName)
                .remove(REFRESH_AFTER_TAPS_PREFIX + packageName)
                .remove(READER_REFRESH_PAGES_PREFIX + packageName)
                .apply();
    }
}
