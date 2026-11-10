// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.provider.Settings;
import java.util.List;

/** Device-wide targets for the two large shortcuts rendered by InkLauncher. */
final class HomeShortcutStore {
    // These names are also consumed by InkLauncher. They live in Secure
    // settings so the two separately sandboxed privileged apps share one
    // device-local source of truth without exporting a provider.
    static final String CLOCK_SETTING = "remarkable_home_clock_component";
    static final String CALENDAR_SETTING = "remarkable_home_calendar_component";

    static final ComponentName DEFAULT_CLOCK = new ComponentName(
            "com.android.deskclock", "com.android.deskclock.DeskClock");
    static final ComponentName DEFAULT_CALENDAR = new ComponentName(
            "com.android.calendar", "com.android.calendar.AllInOneActivity");

    private final Context context;
    private final PackageManager packageManager;

    HomeShortcutStore(Context context) {
        this.context = context;
        packageManager = context.getPackageManager();
    }

    ComponentName selected(String key, ComponentName fallback) {
        final ComponentName custom = custom(key);
        return custom == null ? fallback : custom;
    }

    boolean hasCustom(String key, ComponentName fallback) {
        final ComponentName custom = custom(key);
        return custom != null && !fallback.equals(custom);
    }

    CharSequence label(ComponentName component, CharSequence fallback) {
        try {
            final ActivityInfo info = packageManager.getActivityInfo(component, 0);
            final CharSequence label = info.loadLabel(packageManager);
            return label == null || label.length() == 0 ? fallback : label;
        } catch (PackageManager.NameNotFoundException unavailable) {
            return fallback;
        }
    }

    boolean set(String key, ComponentName component, ComponentName fallback) {
        if (!isLaunchable(component)) return false;
        final String stored = fallback.equals(component) ? null : component.flattenToString();
        return Settings.Secure.putString(context.getContentResolver(), key, stored);
    }

    boolean reset(String key) {
        return Settings.Secure.putString(context.getContentResolver(), key, null);
    }

    boolean isLaunchable(ComponentName candidate) {
        if (candidate == null) return false;
        final List<ResolveInfo> launchers = packageManager.queryIntentActivities(
                launcherQuery(), 0);
        for (ResolveInfo resolved : launchers) {
            final ActivityInfo activity = resolved.activityInfo;
            if (activity != null && activity.enabled && activity.applicationInfo.enabled
                    && candidate.equals(new ComponentName(activity.packageName, activity.name))) {
                return true;
            }
        }
        return false;
    }

    static Intent launcherQuery() {
        return new Intent(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER)
                .addFlags(Intent.FLAG_INCLUDE_STOPPED_PACKAGES);
    }

    private ComponentName custom(String key) {
        final String flattened = Settings.Secure.getString(context.getContentResolver(), key);
        if (flattened == null || flattened.isEmpty()) return null;
        final ComponentName component = ComponentName.unflattenFromString(flattened);
        return isLaunchable(component) ? component : null;
    }
}
