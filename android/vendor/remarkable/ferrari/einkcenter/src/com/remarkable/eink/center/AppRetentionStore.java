// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.content.SharedPreferences;

/** Persistent global budget for user-app processes left in the background. */
final class AppRetentionStore {
    static final String KEY_BACKGROUND_APP_LIMIT = "background-app-limit";
    static final int DEFAULT_BACKGROUND_APP_LIMIT = 0;
    static final int MAX_BACKGROUND_APP_LIMIT = 3;

    private static final String PREFS = "eink_memory_policy";

    private final SharedPreferences preferences;

    AppRetentionStore(Context context) {
        preferences = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** Packages whose background work this app has restricted under the
     * "None" budget, so the restriction can be lifted if the budget grows. */
    private static final String KEY_RESTRICTED = "background-restricted";

    java.util.Set<String> restrictedPackages() {
        return new java.util.HashSet<>(preferences.getStringSet(
                KEY_RESTRICTED, java.util.Collections.emptySet()));
    }

    void setRestricted(String packageName, boolean restricted) {
        final java.util.Set<String> set = restrictedPackages();
        if (restricted) set.add(packageName); else set.remove(packageName);
        preferences.edit().putStringSet(KEY_RESTRICTED, set).apply();
    }

    int backgroundAppLimit() {
        return sanitize(preferences.getInt(
                KEY_BACKGROUND_APP_LIMIT, DEFAULT_BACKGROUND_APP_LIMIT));
    }

    void setBackgroundAppLimit(int limit) {
        preferences.edit().putInt(KEY_BACKGROUND_APP_LIMIT, sanitize(limit)).apply();
    }

    void registerListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        preferences.registerOnSharedPreferenceChangeListener(listener);
    }

    void unregisterListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        preferences.unregisterOnSharedPreferenceChangeListener(listener);
    }

    static int sanitize(int limit) {
        return Math.max(0, Math.min(MAX_BACKGROUND_APP_LIMIT, limit));
    }
}
