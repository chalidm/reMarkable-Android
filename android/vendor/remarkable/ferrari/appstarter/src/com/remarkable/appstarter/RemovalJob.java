// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.appstarter;

import android.content.ComponentName;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Handler;
import android.os.Looper;

/** Complete the per-user disk write before acknowledging permanent removal. */
final class RemovalJob {
    final boolean installed;
    volatile boolean running = true, success;
    volatile Runnable listener;
    private final PackageManager manager;
    private final ComponentName component;
    private final Handler main = new Handler(Looper.getMainLooper());

    RemovalJob(Context context, AppSpec app, boolean installed) {
        manager = context.getApplicationContext().getPackageManager();
        component = new ComponentName(AppSpec.PACKAGE, app.alias);
        this.installed = installed;
    }

    void start() {
        new Thread(() -> {
            try {
                // The normal API defers persistence by ten seconds. A prompt
                // stock switch can terminate Android during that interval.
                // SYNCHRONOUS flushes per-user package restrictions before
                // returning; keep that disk I/O off the UI thread.
                manager.setComponentEnabledSetting(component,
                        PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
                        PackageManager.DONT_KILL_APP | PackageManager.SYNCHRONOUS);
                success = manager.getComponentEnabledSetting(component)
                        == PackageManager.COMPONENT_ENABLED_STATE_DISABLED;
            } catch (RuntimeException rejected) {
                success = false;
            } finally {
                running = false;
                main.post(() -> { if (listener != null) listener.run(); });
            }
        }, "save-shortcut-removal").start();
    }
}
