// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.content.SharedPreferences;

/** Per-package colour profiles. Absence means "inherit the default", exactly
 * like ModeStore's per-app waveform choices. */
final class ColorProfileStore {
    private static final String PREFS = "eink_color_profiles";
    private static final String DEFAULT_KEY = "__default__";
    private final SharedPreferences prefs;

    ColorProfileStore(Context context) {
        prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    ColorProfile defaultProfile() {
        return ColorProfile.decode(prefs.getString(DEFAULT_KEY, null));
    }

    ColorProfile profileFor(String packageName) {
        final ColorProfile explicit = explicitProfileFor(packageName);
        return explicit == null ? defaultProfile() : explicit;
    }

    ColorProfile explicitProfileFor(String packageName) {
        if (packageName == null || !prefs.contains(packageName)) return null;
        return ColorProfile.decode(prefs.getString(packageName, null));
    }

    void setDefault(ColorProfile profile) {
        prefs.edit().putString(DEFAULT_KEY, profile.copy().sanitize().encode()).apply();
    }

    /** Null clears the explicit value and restores default inheritance. */
    void setProfile(String packageName, ColorProfile profile) {
        if (packageName == null) {
            if (profile != null) setDefault(profile);
            return;
        }
        final SharedPreferences.Editor editor = prefs.edit();
        if (profile == null) editor.remove(packageName);
        else editor.putString(packageName, profile.copy().sanitize().encode());
        editor.apply();
    }

    void registerListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.registerOnSharedPreferenceChangeListener(listener);
    }

    void unregisterListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.unregisterOnSharedPreferenceChangeListener(listener);
    }
}
