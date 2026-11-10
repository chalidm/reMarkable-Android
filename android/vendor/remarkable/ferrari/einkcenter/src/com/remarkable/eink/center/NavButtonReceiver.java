// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.SystemClock;
import android.util.Log;

/** Carries the navigation bar's five e-ink buttons into this package.
 *
 *  The buttons live in the system's navigation surfaces - Launcher3's taskbar
 *  and SystemUI's navigation bar - and neither can drive the panel itself:
 *  the host's control socket is reachable only to this package's UID. So the
 *  buttons broadcast, and the work happens here.
 */
public final class NavButtonReceiver extends BroadcastReceiver {

    private static final String TAG = "EinkNavButton";

    /** Refresh the panel now. */
    public static final String ACTION_REFRESH = "com.remarkable.eink.center.action.FULL_REFRESH";
    /** Boolean extra: coalesce asynchronous shade frames before refreshing. */
    public static final String EXTRA_SETTLED = "settled";
    /** Boolean extra: this settled endpoint came from InkLauncher's loaded,
     * focused Home surface rather than from a generic overlay. */
    public static final String EXTRA_HOME_SETTLED = "home_settled";
    /** Open the waveform picker for the app currently in front. */
    public static final String ACTION_QUICK_MODE = "com.remarkable.eink.center.action.QUICK_MODE";
    /** Idempotently show the picker after a host-classified long marker tap. */
    public static final String ACTION_SHOW_QUICK_MODE =
            "com.remarkable.eink.center.action.SHOW_QUICK_MODE";
    /** Toggle universal low-latency host ink for the app currently in front. */
    public static final String ACTION_FAST_INK =
            "com.remarkable.eink.center.action.FAST_INK_TOGGLE";
    /** Toggle marker-only short-tap refresh / long-tap mode picker. */
    public static final String ACTION_PEN_REFRESH =
            "com.remarkable.eink.center.action.PEN_REFRESH_TOGGLE";
    private static void dismissOpenSheet(Context context) {
        QuickModeOverlay.dismiss();
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        final String action = intent == null ? null : intent.getAction();
        if (ACTION_REFRESH.equals(action)) {
            final boolean settled = intent.getBooleanExtra(EXTRA_SETTLED, false);
            final boolean homeSettled = intent.getBooleanExtra(
                    EXTRA_HOME_SETTLED, false);
            // Any navigation button closes the sheet, including this one: it
            // does not change what is in front, so nothing else would.
            final boolean closedOverlay = QuickModeOverlay.dismissForExternalRefresh();
            // The RPC blocks on the host socket, so it must not run on the
            // main thread: this is dispatched from a button press and the
            // panel update itself takes a moment.
            final BroadcastReceiver.PendingResult pending = goAsync();
            new Thread(() -> {
                try {
                    if (homeSettled && !HostControl.noteHomeSettled()) {
                        Log.w(TAG, "host did not record the Home endpoint");
                    }
                    final boolean accepted = settled || closedOverlay
                            ? HostControl.settledFullRefresh()
                            : HostControl.fullRefresh();
                    if (!accepted) Log.w(TAG, "full refresh was refused");
                } finally {
                    pending.finish();
                }
            }, settled ? "eink-settled-refresh" : "eink-refresh").start();
            return;
        }
        if (ACTION_QUICK_MODE.equals(action)) {
            DisplayModeService.requestQuickMode(context, false, SystemClock.uptimeMillis());
            return;
        }
        if (ACTION_SHOW_QUICK_MODE.equals(action)) {
            // rm-inkd has already proved that this was a long, stationary
            // marker contact. Use show rather than toggle so a repeated host
            // delivery can never close an overlay that is already visible.
            DisplayModeService.requestQuickMode(context, true, SystemClock.uptimeMillis());
            return;
        }
        if (ACTION_FAST_INK.equals(action)) {
            dismissOpenSheet(context);
            DisplayModeService.requestFastInkToggle(context);
            return;
        }
        if (ACTION_PEN_REFRESH.equals(action)) {
            dismissOpenSheet(context);
            try {
                context.startForegroundService(new Intent(context, DisplayModeService.class));
            } catch (Throwable error) {
                Log.w(TAG, "could not wake display-mode watcher", error);
            }
            final BroadcastReceiver.PendingResult pending = goAsync();
            final Context app = context.getApplicationContext();
            new Thread(() -> {
                try {
                    if (!DisplayModeService.togglePenRefresh(app))
                        Log.w(TAG, "pen refresh toggle was refused");
                } finally {
                    pending.finish();
                }
            }, "eink-pen-refresh-toggle").start();
        }
    }
}
