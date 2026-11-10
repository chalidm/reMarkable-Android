// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.util.List;

/** Explicit bridge from the platform navigation bar to the overlay service. */
public final class NavToggleReceiver extends BroadcastReceiver {
    static final String ACTION_TOGGLE = "com.remarkable.marginnotes.action.TOGGLE";
    static final String ACTION_CLOSE = "com.remarkable.marginnotes.action.CLOSE";
    static final String EXTRA_TARGET = "targetPackage";
    private static final String TAG = "MarginNotes";

    @Override public void onReceive(Context context, Intent received) {
        final String action = received == null ? null : received.getAction();
        if (!ACTION_TOGGLE.equals(action) && !ACTION_CLOSE.equals(action)) return;
        final Intent service = new Intent(context, MarginNotesService.class)
                .setAction(action);
        if (ACTION_TOGGLE.equals(action)) {
            final String target = foregroundPackage(context);
            if (target != null) service.putExtra(EXTRA_TARGET, target);
        }
        try {
            context.startForegroundService(service);
        } catch (Throwable error) {
            Log.w(TAG, "could not toggle margin-note overlay", error);
        }
    }

    /** The package the user is actually looking at.
     *
     * The focused root task is authoritative: getRunningTasks orders by task
     * recency, which can disagree with what is on screen (a background app
     * whose task was touched more recently stays at index zero). That skew
     * once resolved margin-note toggles to the wrong app and then made the
     * session watchdog tear the overlay down seconds after it opened - the
     * strokes vanished with the window. The recency list remains only as a
     * fallback for the unlikely case that the focused-task call fails.
     */
    static String foregroundPackage(Context context) {
        try {
            final ActivityTaskManager.RootTaskInfo focused =
                    ActivityTaskManager.getService().getFocusedRootTaskInfo();
            if (focused != null && focused.topActivity != null) {
                final String packageName = focused.topActivity.getPackageName();
                if (!context.getPackageName().equals(packageName)) return packageName;
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not read the focused task", error);
        }
        try {
            final ActivityManager manager = context.getSystemService(ActivityManager.class);
            final List<ActivityManager.RunningTaskInfo> tasks = manager == null
                    ? null : manager.getRunningTasks(4);
            if (tasks == null) return null;
            for (ActivityManager.RunningTaskInfo task : tasks) {
                final ComponentName top = task.topActivity;
                if (top == null) continue;
                final String packageName = top.getPackageName();
                if (!context.getPackageName().equals(packageName)) return packageName;
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not identify foreground app", error);
        }
        return null;
    }
}
