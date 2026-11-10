// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.provider.Settings;

/** Overlay windows do not survive a guest restart; retire stale navbar state. */
public final class StartupReceiver extends BroadcastReceiver {
    @Override public void onReceive(Context context, Intent intent) {
        if (intent == null || !Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) return;
        Settings.Secure.putInt(context.getContentResolver(),
                MarginNotesService.ACTIVE_SETTING, 0);
        Settings.Secure.putString(context.getContentResolver(),
                MarginNotesService.PACKAGE_SETTING, "");
    }
}
