// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Activity;
import android.os.Bundle;
import android.os.SystemClock;

/** Compatibility trampoline for callers that cached the old component.
 *
 * The navbar no longer launches an Activity: {@link QuickModeOverlay} adds a
 * bounded system window from the already-running watcher process. Keeping this
 * private component makes an in-flight intent from an older SystemUI harmless
 * across an overlay update without reintroducing task/window churn.
 */
public final class QuickModeActivity extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        QuickModeOverlay.show(this, SystemClock.uptimeMillis());
        finish();
        overridePendingTransition(0, 0);
    }
}
