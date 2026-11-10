// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.ink;

import android.content.Context;
import android.content.pm.PackageManager;

/** Capability selection, not authorization: rm-inkd still checks kernel credentials. */
public final class HostInkAccess {
    private HostInkAccess() {}

    public static boolean supportsNativeInk(Context context, String packageName) {
        try {
            final PackageManager packages = context.getPackageManager();
            return hasNativeIdentity(packages.getApplicationInfo(packageName, 0).uid,
                    packages.getPackageGids(packageName));
        } catch (PackageManager.NameNotFoundException | SecurityException error) {
            return false;
        }
    }

    /** Shared AID_SYSTEM installs retain that identity after an APK update.
     * Their union of permission GIDs must never be mistaken for app authority.
     * Android's ordinary app IDs occupy 10000..19999 within each user range. */
    public static boolean hasNativeIdentity(int uid, int[] groups) {
        final int appId = uid % 100000;
        if (uid < 0 || appId < 10000 || appId > 19999 || groups == null) return false;
        boolean control = false;
        boolean ink = false;
        for (int group : groups) {
            control |= group == 2900;
            ink |= group == 2905;
        }
        return control && ink;
    }
}
