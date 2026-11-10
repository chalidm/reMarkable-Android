// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.provision;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

public final class BootCompletedReceiver extends BroadcastReceiver {
    @Override public void onReceive(Context context, Intent intent) {
        if (!Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) {
            return;
        }
        // Keep the receiver (and process) alive across the asynchronous
        // RoleManager.addRoleHolderAsUser callback that pins the HOME role.
        // Without goAsync() the receiver returns immediately and the role
        // callback — hence the provisioning marker — can be dropped, which
        // shows up on a fresh data image where the launcher is not already
        // HOME (the preserved-data path took the synchronous branch).
        final PendingResult pending = goAsync();
        final Context appContext = context.getApplicationContext();
        Log.i("EinkUiDefaults", "Early BOOT_COMPLETED provisioning pass started");
        try {
            EinkUiDefaults.apply(appContext, pending::finish);
        } catch (Throwable error) {
            Log.e("EinkUiDefaults", "E-ink defaults were not applied", error);
            pending.finish();
        }
    }
}
