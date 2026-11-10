// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.provision;

import android.app.ActivityManager;
import android.app.role.RoleManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.pm.PackageManager;
import android.content.om.OverlayIdentifier;
import android.content.om.OverlayManager;
import android.content.om.OverlayManagerTransaction;
import android.os.Process;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import com.android.internal.widget.LockPatternUtils;

/**
 * Boot-time enforcement of the e-ink-first defaults documented in
 * docs/EINK_UI.md. The SettingsProvider overlay only reaches data images
 * created from scratch, the shipped provider has no animator-scale default
 * resource at all, and the persistent 8 GiB data image predates these
 * defaults; so the running system is converged here instead. Every step is
 * individually guarded and idempotent, and the version marker is written
 * only once every step succeeded and the home role is confirmed, so an
 * incomplete pass simply retries on the next boot.
 */
final class EinkUiDefaults {
    private static final String TAG = "EinkUiDefaults";
    /** Bump to re-apply the defaults on already-provisioned data images.
     *  2: mark setup complete (taskbar layout) and disable the lock screen.
     *  3: use Android's native close-to-sleep/open-to-wake folio policy.
     *  4: disable Settings ActivityEmbedding while low-RAM TaskFragments were
     *     incorrectly coerced back to fullscreen.
     *  5: enable the repaired tablet Settings layout. */
    private static final int VERSION = 5;
    private static final String VERSION_SETTING = "remarkable_eink_ui";
    private static final String HOME_PACKAGE = "com.remarkable.inklauncher";
    private static final String SYSTEMUI_PACKAGE = "com.android.systemui";
    private static final String RESIDENT_TRIM_SETTING = "remarkable_eink_resident_trim";
    private static final String RESIDENT_TRIM_BOOT_SETTING =
            "remarkable_eink_resident_trim_boot";
    private static final int MAX_CACHED_PROCESSES = 8;
    private static final String[] RESIDENT_TRIM_PACKAGES = {
            "com.android.nfc",
            "com.android.printspooler"
    };

    private EinkUiDefaults() {}

    static void apply(Context context) {
        apply(context, () -> {});
    }

    /**
     * @param done invoked exactly once when provisioning has settled, whether
     *             it completed, was already done, or deferred to the next
     *             boot. Lets a BroadcastReceiver hold its process alive
     *             (goAsync) across the asynchronous HOME-role grant.
     */
    static void apply(Context context, Runnable done) {
        ContentResolver resolver = context.getContentResolver();
        // config_customizedMaxCachedProcesses is only ActivityManager's
        // baseline. DeviceConfig and a stale runtime override can win over it,
        // which is why dumpsys previously showed an effective 16 even when a
        // different RRO was expected. Reassert the explicit runtime limit on
        // every boot, before the version fast-path, so CUR_MAX_CACHED_PROCESSES
        // is the value the OOM adjuster actually enforces.
        enforceCachedProcessLimit();
        // Apply at most one reversible base-package trim per Android boot. This
        // keeps NFC and printing independently measurable and leaves both APKs
        // installed for an operator to re-enable later.
        applyNextResidentPackageTrim(context);
        if (Settings.Global.getInt(resolver, VERSION_SETTING, 0) >= VERSION) {
            done.run();
            return;
        }
        // Best-effort cleanup, deliberately NOT part of the success gate: the
        // first monet-enabled bring-up boots left fabricated
        // com.android.systemui:neutral/:accent overlays enabled in a preserved
        // data image, which outrank the static monochrome palette, so retire
        // them. On a fresh data image (flag_monet off from the start) those
        // overlays never existed and the disable transaction fails — that must
        // not block provisioning, or the HOME role is never pinned.
        disableStaleDynamicColorOverlays(context);

        boolean allApplied = true;
        // Motion off. Zero animator scale also disables both overscroll
        // effects: EdgeEffect reports TYPE_NONE while animators are disabled.
        allApplied &= step("window animation scale", () ->
                Settings.Global.putFloat(resolver, Settings.Global.WINDOW_ANIMATION_SCALE, 0f));
        allApplied &= step("transition animation scale", () ->
                Settings.Global.putFloat(resolver, Settings.Global.TRANSITION_ANIMATION_SCALE, 0f));
        allApplied &= step("animator duration scale", () ->
                Settings.Global.putFloat(resolver, Settings.Global.ANIMATOR_DURATION_SCALE, 0f));
        // The framework overlay supplies this default for fresh userdata.
        // SettingsProvider copied the old value (none) into preserved data,
        // so migrate it once instead of overwriting a future user choice on
        // every boot. WindowManager reads this setting at each SW_LID edge.
        allApplied &= step("folio lid behavior", () ->
                Settings.Global.putInt(resolver, Settings.Global.LID_BEHAVIOR, 1));
        // AOSP Settings' ActivityEmbedding layout gives this 1137dp portrait
        // display a persistent category pane and a detail pane. Version 4
        // disabled it as a stopgap because the low-RAM framework coerced both
        // bounded TaskFragments to fullscreen, causing the detail fragment to
        // occlude and stop the menu. The framework now keeps organizer-created
        // embedded fragments in multi-window mode without enabling the legacy
        // system-wide split-screen feature, so migrate preserved userdata back
        // to the native tablet layout.
        allApplied &= step("two-pane Settings", () ->
                Settings.Global.putString(resolver, "settings_support_large_screen", "true"));
        // Black-on-white theme. No status-bar battery-percent write: that
        // Settings.System key is outside the writable allowlist for every
        // non-system UID (measured on device), and the launcher header
        // already carries the high-contrast textual battery readout.
        allApplied &= step("night mode off", () ->
                Settings.Secure.putInt(resolver, Settings.Secure.UI_NIGHT_MODE, 1));
        // Mark the device set up. There is no setup wizard on this build, and
        // while these stay 0 the system behaves as if one were still running:
        // most visibly the Launcher3 taskbar takes its setup layout, which
        // start-aligns the navigation buttons with no spacing between them and
        // suppresses the taskbar app icons entirely.
        allApplied &= step("device provisioned", () ->
                Settings.Global.putInt(resolver, Settings.Global.DEVICE_PROVISIONED, 1));
        allApplied &= step("user setup complete", () ->
                Settings.Secure.putInt(resolver, Settings.Secure.USER_SETUP_COMPLETE, 1));
        // No keyguard. config_disableLockscreenByDefault already covers a
        // device with no credential, but that is only consulted while none is
        // set; recording the explicit preference makes it stick. This writes
        // through LockPatternUtils on purpose: Settings.Secure "lockscreen.
        // disabled" is only read by a one-time migration that has long since
        // run on a preserved data image, so writing it there does nothing.
        allApplied &= step("lock screen disabled", () ->
                new LockPatternUtils(context).setLockScreenDisabled(true, UserHandle.USER_SYSTEM));
        if (allApplied) {
            pinHomeRole(context, done);
        } else {
            Log.w(TAG, "Provisioning incomplete; retrying on the next boot");
            done.run();
        }
    }

    private static void enforceCachedProcessLimit() {
        step("cached process limit", () ->
                ActivityManager.getService().setProcessLimit(MAX_CACHED_PROCESSES));
    }

    private static void applyNextResidentPackageTrim(Context context) {
        ContentResolver resolver = context.getContentResolver();
        int bootCount = Settings.Global.getInt(resolver, Settings.Global.BOOT_COUNT, -1);
        PackageManager packages = context.getPackageManager();
        ResidentTrimPolicy.State[] states = readResidentStates(packages);
        int next = ResidentTrimPolicy.next(states);
        int previousBoot = Settings.Global.getInt(resolver, RESIDENT_TRIM_BOOT_SETTING, -1);
        // One reversible write per boot. A deliberately enabled package is a
        // user decision; do not undo it on subsequent boots or APK updates.
        if (next >= 0 && bootCount >= 0 && previousBoot != bootCount) {
            String packageName = RESIDENT_TRIM_PACKAGES[next];
            step("disable unused resident package " + packageName, () ->
                    packages.setApplicationEnabledSetting(packageName,
                            PackageManager.COMPONENT_ENABLED_STATE_DISABLED_USER, 0));
            states = readResidentStates(packages);
        }
        // Re-read after mutation. A swallowed exception or stale legacy marker
        // must never claim that an enabled service has been trimmed.
        Settings.Global.putInt(resolver, RESIDENT_TRIM_SETTING,
                ResidentTrimPolicy.completed(states));
        StringBuilder report = new StringBuilder();
        for (int i = 0; i < states.length; i++) {
            if (i > 0) report.append(',');
            report.append(RESIDENT_TRIM_PACKAGES[i]).append('=').append(states[i].name());
        }
        Settings.Global.putString(resolver, "remarkable_eink_resident_trim_state",
                report.toString());
        Settings.Global.putInt(resolver, RESIDENT_TRIM_BOOT_SETTING, bootCount);
        Log.i(TAG, "Resident package state: " + report);
    }

    private static ResidentTrimPolicy.State[] readResidentStates(PackageManager packages) {
        ResidentTrimPolicy.State[] states = new ResidentTrimPolicy.State[RESIDENT_TRIM_PACKAGES.length];
        for (int i = 0; i < states.length; i++) {
            String name = RESIDENT_TRIM_PACKAGES[i];
            try {
                packages.getApplicationInfo(name, PackageManager.MATCH_DISABLED_COMPONENTS);
                states[i] = ResidentTrimPolicy.classify(true, packages.getApplicationEnabledSetting(name));
            } catch (PackageManager.NameNotFoundException absent) {
                states[i] = ResidentTrimPolicy.State.ABSENT;
            } catch (RuntimeException error) {
                states[i] = ResidentTrimPolicy.State.UNKNOWN;
                Log.w(TAG, "Cannot inspect resident package " + name, error);
            }
        }
        return states;
    }

    private interface Step {
        void run() throws Exception;
    }

    private static boolean step(String label, Step action) {
        try {
            action.run();
            return true;
        } catch (Throwable error) {
            Log.e(TAG, "E-ink default failed: " + label, error);
            return false;
        }
    }

    private static void disableStaleDynamicColorOverlays(Context context) {
        OverlayManager overlays = context.getSystemService(OverlayManager.class);
        if (overlays == null) {
            Log.w(TAG, "Overlay manager unavailable; skipping dynamic-color cleanup");
            return;
        }
        // Disable each independently so an absent overlay (fresh data image)
        // does not prevent retiring one that is present, and never propagate a
        // failure — this is cleanup, not a provisioning prerequisite.
        for (String name : new String[] {"neutral", "accent"}) {
            try {
                OverlayManagerTransaction.Builder transaction =
                        new OverlayManagerTransaction.Builder();
                transaction.setEnabled(new OverlayIdentifier(SYSTEMUI_PACKAGE, name), false, 0);
                overlays.commit(transaction.build());
            } catch (Throwable error) {
                Log.i(TAG, "No stale " + name + " overlay to retire: " + error.getMessage());
            }
        }
    }

    private static void pinHomeRole(Context context, Runnable done) {
        RoleManager roles = context.getSystemService(RoleManager.class);
        if (roles == null) {
            Log.w(TAG, "Role manager unavailable; leaving e-ink provisioning unfinished");
            done.run();
            return;
        }
        if (roles.getRoleHolders(RoleManager.ROLE_HOME).contains(HOME_PACKAGE)) {
            markProvisioned(context);
            done.run();
            return;
        }
        roles.addRoleHolderAsUser(RoleManager.ROLE_HOME, HOME_PACKAGE, 0,
                Process.myUserHandle(), context.getMainExecutor(), granted -> {
                    if (granted) {
                        markProvisioned(context);
                    } else {
                        Log.w(TAG, "Home role was refused; e-ink provisioning retries next boot");
                    }
                    done.run();
                });
    }

    private static void markProvisioned(Context context) {
        Settings.Global.putInt(context.getContentResolver(), VERSION_SETTING, VERSION);
        Log.i(TAG, "E-ink UI defaults applied at version " + VERSION);
    }
}
