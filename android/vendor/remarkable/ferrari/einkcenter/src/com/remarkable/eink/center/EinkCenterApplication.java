// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Application;

/** System display controls must recover with their process, not only at boot.
 * Persistence protects the controller from ordinary cached-app eviction; it
 * does not hold a wake lock or opt the tablet out of suspend. */
public final class EinkCenterApplication extends Application {
    @Override public void onCreate() {
        super.onCreate();
        DisplayModeService.ensureStarted(this);
    }
}
