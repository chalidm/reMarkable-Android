// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.AppOpsManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Process;
import android.provider.Settings;
import android.text.TextUtils;
import android.util.Log;

/** Starts the foreground watcher at boot. The watcher no longer depends on the
 *  usage-access appop (it reads the task stack and grants that appop itself),
 *  so it is started unconditionally — gating it here is what previously left it
 *  permanently deferred and made per-app modes appear to do nothing. */
public final class StartupReceiver extends BroadcastReceiver {
    @Override public void onReceive(Context context, Intent intent) {
        final String action = intent == null ? null : intent.getAction();
        if (!Intent.ACTION_BOOT_COMPLETED.equals(action)
                && !Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)) return;
        DisplayModeService.ensureStarted(context);
        if (!Intent.ACTION_BOOT_COMPLETED.equals(action)) return;
        Log.i("EinkCenter", "display-mode watcher started at boot");
        nameDevice(context);
        retireCamera(context);
        removeAnimations(context);
    }

    /** Keeps "Remove animations" on.
     *
     *  Accessibility's switch is not a setting of its own: it reports on when
     *  all three animation scales are zero, and writes 1 to all three when
     *  turned off. Zero is the only sane default on a panel that repaints in
     *  hundreds of milliseconds - an animation is a burst of full-panel
     *  updates the user waits through - and zero animator scale also disables
     *  both overscroll effects, because EdgeEffect reports TYPE_NONE while
     *  animators are off.
     *
     *  SettingsProvider's shipped defaults can only carry two of the three:
     *  there is no def_animator_duration_scale resource, and a resource
     *  overlay can only replace resources that exist. They are therefore
     *  applied here, at every boot, independently of EinkProvision, which
     *  owns the rest of the first-boot defaults, so they do not depend on
     *  first-boot provisioning having completed.
     *  Re-applying is harmless: a user who
     *  deliberately turns animations back on gets them back until the next
     *  boot, which is the same contract as every other default here. */
    private static void removeAnimations(Context context) {
        final String[] scales = {
            Settings.Global.WINDOW_ANIMATION_SCALE,
            Settings.Global.TRANSITION_ANIMATION_SCALE,
            Settings.Global.ANIMATOR_DURATION_SCALE,
        };
        for (String scale : scales) {
            try {
                if (Settings.Global.getFloat(context.getContentResolver(), scale, 1f) == 0f) {
                    continue;
                }
                Settings.Global.putFloat(context.getContentResolver(), scale, 0f);
                Log.i("EinkCenter", "animations removed: " + scale);
            } catch (RuntimeException problem) {
                Log.w("EinkCenter", "could not zero " + scale + ": " + problem);
            }
        }
    }

    /** Camera packages this device has no use for.
     *
     *  There is no camera in the hardware, so a camera app can only ever fail,
     *  and the gallery it brings along is dead weight in the launcher. They
     *  live in the pinned base image, which the overlay cannot delete from, so
     *  they are disabled instead - which removes them from the launcher and
     *  stops them being started by an intent. */
    private static final String[] CAMERA_PACKAGES = {
        "com.android.camera2",
        "com.android.cameraextensions",
        "com.android.gallery3d",
    };

    private static void retireCamera(Context context) {
        final PackageManager packages = context.getPackageManager();
        for (String name : CAMERA_PACKAGES) {
            try {
                if (packages.getApplicationEnabledSetting(name)
                        == PackageManager.COMPONENT_ENABLED_STATE_DISABLED) {
                    continue;
                }
                packages.setApplicationEnabledSetting(
                        name, PackageManager.COMPONENT_ENABLED_STATE_DISABLED, 0);
                Log.i("EinkCenter", "disabled " + name);
            } catch (IllegalArgumentException absent) {
                // Not in this build; nothing to retire.
            } catch (SecurityException denied) {
                Log.w("EinkCenter", "cannot disable " + name, denied);
            }
        }
    }

    /** Names the device for the user-visible places that ask.
     *
     *  Build.MODEL now carries the same product name for MTP and fresh data,
     *  but Settings.Global.DEVICE_NAME persists across upgrades. Keep this
     *  migration so an existing install that once stored the reDroid build
     *  target converges to the user-facing name too. */
    private static void nameDevice(Context context) {
        final String wanted = context.getString(R.string.device_name);
        try {
            final String current =
                    Settings.Global.getString(context.getContentResolver(), "device_name");
            if (TextUtils.equals(current, wanted)) return;
            Settings.Global.putString(context.getContentResolver(), "device_name", wanted);
            Log.i("EinkCenter", "device named \"" + wanted + "\"");
        } catch (SecurityException denied) {
            Log.w("EinkCenter", "cannot set the device name", denied);
        }
    }

    static boolean hasUsageAccess(Context context) {
        AppOpsManager appOps = context.getSystemService(AppOpsManager.class);
        if (appOps == null) return false;
        final int mode = appOps.unsafeCheckOpNoThrow(AppOpsManager.OPSTR_GET_USAGE_STATS,
                Process.myUid(), context.getPackageName());
        return mode == AppOpsManager.MODE_ALLOWED;
    }
}
