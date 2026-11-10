// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.AppOpsManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.app.TaskStackListener;
import android.app.usage.UsageEvents;
import android.app.usage.UsageStatsManager;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.database.ContentObserver;
import android.graphics.Insets;
import android.graphics.Rect;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.FileObserver;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowMetrics;
import com.remarkable.ink.HostInkAccess;
import java.util.ArrayDeque;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.function.Consumer;
import org.json.JSONObject;

/**
 * Foreground watcher: task-stack callbacks apply a package's waveform as soon
 * as it reaches the front. A low-rate poll remains as a watchdog for unusual
 * system transitions that do not emit a callback.
 *
 * The top package comes from ActivityManager.getRunningTasks, which this app
 * may call because it is a platform-signed privileged app holding
 * REAL_GET_TASKS. That deliberately avoids UsageStats as the primary source:
 * PACKAGE_USAGE_STATS is an appop-gated permission that is NOT granted by
 * holding the permission alone, so the watcher used to silently never start.
 * UsageStats stays as a fallback, and the appop is self-granted below.
 */
public final class DisplayModeService extends Service {
    private static final String TAG = "EinkCenter";
    private static final String CHANNEL = "eink_center_watcher";
    private static final int NOTIFICATION_ID = 1;
    private static final long POLL_INTERVAL_MS = 30_000;
    private static final long LOOKBACK_MS = 10_000;
    /** Must remain shorter than sleepd's screen-state lease. */
    private static final long SLEEP_HEARTBEAT_MS = 5_000;
    private static final long FAST_INK_HEARTBEAT_MS = 4_000;
    private static final String HOST_RUNTIME_DIR = "/dev/remarkable";
    private static final String HOST_RESUME_PROBE = "sleep-resume-probe";
    static final String FAST_INK_ACTIVE_SETTING = "remarkable_fast_ink_active";
    static final String FAST_INK_PACKAGE_SETTING = "remarkable_fast_ink_package";
    static final String PEN_REFRESH_ACTIVE_SETTING = "remarkable_pen_refresh_active";
    private static final String MARGIN_NOTES_ACTIVE_SETTING =
            "remarkable_margin_notes_active";
    private static final String MARGIN_NOTES_PACKAGE = "com.remarkable.marginnotes";
    private static final String MARGIN_NOTES_RECEIVER =
            "com.remarkable.marginnotes.NavToggleReceiver";
    private static final String MARGIN_NOTES_CLOSE =
            "com.remarkable.marginnotes.action.CLOSE";
    private static final Object PEN_REFRESH_LOCK = new Object();

    private UsageStatsManager usageStats;
    private ActivityManager activityManager;
    private PackageManager packageManager;
    private PowerManager powerManager;
    private ModeStore store;
    private ColorProfileStore colorStore;
    private TuningStore tuning;
    private AppRetentionStore appRetention;
    private HandlerThread thread;
    private Handler handler;
    private NavigationGuide navigationGuide;
    private String currentPackage = "";
    // Component identity never leaves Android. A real in-package Activity
    // transition (library -> reader) is signalled separately from a package or
    // process launch, so an unattended startup chain cannot reset cold-process
    // evidence and impersonate several warm launches.
    private String currentActivity = "";
    /** The last foreground package that was not one of our own activities.
     *
     * The task-less quick-mode overlay no longer changes this value, but the
     * remembered target also covers process startup and the compatibility
     * Activity trampoline. */
    private static volatile String lastAppPackage = "";
    private static volatile DisplayModeService activeInstance;
    private boolean watcherStarted;
    private static final String EXTRA_OVERLAY_REQUEST_TIME = "overlay_request_uptime";

    static void ensureStarted(Context context) {
        try {
            context.startForegroundService(new Intent(context, DisplayModeService.class));
        } catch (RuntimeException error) {
            // An early process start can precede Android's service readiness.
            // BOOT_COMPLETED and the protected navbar entry retry explicitly.
            Log.w(TAG, "could not start display-mode watcher", error);
        }
    }

    static void requestFastInkToggle(Context context) {
        try {
            context.startForegroundService(new Intent(context, DisplayModeService.class)
                    .setAction(NavButtonReceiver.ACTION_FAST_INK));
        } catch (RuntimeException error) {
            Log.w(TAG, "could not recover fast-ink controller", error);
        }
    }

    /** Preserve the immediate warm path, but revive and initialize the watcher
     * before opening a per-app sheet after process/service loss. */
    static void requestQuickMode(Context context, boolean showOnly, long requestedAtMs) {
        final DisplayModeService service = activeInstance;
        if (service != null && service.watcherStarted && !targetPackage().isEmpty()) {
            if (showOnly) QuickModeOverlay.show(context, requestedAtMs);
            else QuickModeOverlay.toggle(context, requestedAtMs);
            return;
        }
        try {
            context.startForegroundService(new Intent(context, DisplayModeService.class)
                    .setAction(showOnly ? NavButtonReceiver.ACTION_SHOW_QUICK_MODE
                            : NavButtonReceiver.ACTION_QUICK_MODE)
                    .putExtra(EXTRA_OVERLAY_REQUEST_TIME, requestedAtMs));
        } catch (RuntimeException error) {
            Log.w(TAG, "could not recover quick-mode controller", error);
        }
    }

    /** The package the quick-mode overlay should act on, or "" if unknown. */
    static String targetPackage() {
        return lastAppPackage;
    }

    static boolean penRefreshRequested(Context context) {
        return Settings.Secure.getInt(context.getContentResolver(),
                PEN_REFRESH_ACTIVE_SETTING, 0) != 0;
    }

    /** Synchronous host arbitration, called only from receiver/service worker
     *  threads. Enabling this mode retires both predictive-write choices and
     *  publishes all three navbar states as one logical transition. */
    static boolean setPenRefreshEnabled(Context context, boolean enabled) {
        final Context app = context.getApplicationContext();
        synchronized (PEN_REFRESH_LOCK) {
            if (!HostInkController.setPenRefresh(enabled)) return false;
            if (enabled) {
                final String target = targetPackage();
                if (target != null && !target.isEmpty())
                    new ModeStore(app).setFastInkWidth(target, 0);
                try {
                    Settings.Secure.putInt(app.getContentResolver(),
                            FAST_INK_ACTIVE_SETTING, 0);
                    final Intent close = new Intent(MARGIN_NOTES_CLOSE);
                    close.setClassName(MARGIN_NOTES_PACKAGE, MARGIN_NOTES_RECEIVER);
                    close.addFlags(Intent.FLAG_RECEIVER_FOREGROUND);
                    app.sendBroadcastAsUser(close, UserHandle.CURRENT);
                } catch (Throwable error) {
                    Log.w(TAG, "could not retire conflicting write overlay", error);
                }
            }
            try {
                Settings.Secure.putInt(app.getContentResolver(),
                        PEN_REFRESH_ACTIVE_SETTING, enabled ? 1 : 0);
            } catch (Throwable error) {
                // Keep the host and UI truthful if publishing the toggle fails.
                if (enabled) HostInkController.setPenRefresh(false);
                Log.w(TAG, "could not publish pen refresh state", error);
                return false;
            }
            final DisplayModeService service = activeInstance;
            if (service != null && service.handler != null) {
                service.handler.post(() -> {
                    if (enabled) {
                        service.fastInkActive = false;
                        service.fastInkPackage = "";
                        service.fastInkWidth = 0;
                        service.fastInkBounds.setEmpty();
                        service.publishFastInkState(false, service.currentPackage);
                    }
                    service.scheduleForegroundRefresh();
                });
            }
            Log.i(TAG, "pen refresh " + (enabled ? "enabled" : "disabled"));
            return true;
        }
    }

    static boolean togglePenRefresh(Context context) {
        return setPenRefreshEnabled(context, !penRefreshRequested(context));
    }

    /** Apply a picker choice before its overlay surface is removed.
     *
     * Preference listeners remain the repair path, but this direct ordered
     * call prevents selection from waiting for a task callback and guarantees
     * that the reveal frame sees the newly chosen host policy. Completion is
     * always delivered on the main thread. */
    static void applyModeSelection(String packageName, DisplayMode mode,
            Consumer<Boolean> completion) {
        final DisplayModeService service = activeInstance;
        final Runnable apply = () -> {
            final long startedMs = SystemClock.uptimeMillis();
            final boolean applied = HostControl.setMode(mode.wire);
            if (service != null && service == activeInstance) {
                if (applied && packageName.equals(service.currentPackage)) {
                    service.appliedMode = mode;
                } else {
                    service.scheduleForegroundRefresh();
                }
            }
            Log.i(TAG, "direct picker mode " + mode.wire + " for " + packageName
                    + " completed in " + (SystemClock.uptimeMillis() - startedMs) + " ms");
            new Handler(Looper.getMainLooper()).post(() -> completion.accept(applied));
        };
        if (service != null && service.handler != null) {
            service.handler.postAtFrontOfQueue(apply);
        } else {
            new Thread(apply, "eink-mode-selection").start();
        }
    }

    /** Coalesced live preview used by the overlay's sliders. Intermediate
     * thumb positions wait briefly; release/reset is sent immediately. */
    static void applyColorSelection(String packageName, ColorProfile profile,
            boolean finalChange) {
        final DisplayModeService service = activeInstance;
        final ColorProfile snapshot = profile.copy();
        if (service == null || service.handler == null) {
            if (finalChange) {
                new Thread(() -> HostControl.setColorAdjustment(snapshot),
                        "eink-color-selection").start();
            }
            return;
        }
        service.handler.post(() -> {
            service.pendingColorPackage = packageName;
            service.pendingColorProfile = snapshot;
            service.handler.removeCallbacks(service.colorPreview);
            service.handler.postDelayed(service.colorPreview, finalChange ? 0 : 60);
        });
    }

    /** Apply the overlay's per-app delay/cleanup values immediately. The
     * preference listener remains the retry path if the host is restarting. */
    static void applyAppBehaviorSelection(String packageName,
            DisplayProfile profile) {
        final DisplayModeService service = activeInstance;
        final DisplayProfile snapshot = profile.copy().sanitize();
        final Runnable apply = () -> {
            final boolean applied = HostControl.setAppBehavior(snapshot);
            if (service != null && service == activeInstance) {
                if (applied && packageName.equals(service.currentPackage)) {
                    service.appliedUpdateDelayEnabled =
                            snapshot.updateDelayEnabled;
                    service.appliedUpdateDelayMs = snapshot.updateDelayMs;
                    service.appliedAnimationDetectEnabled =
                            snapshot.animationDetectEnabled;
                    service.appliedAnimationAreaPercent =
                            snapshot.animationAreaPercent;
                    service.appliedAutoRefreshEnabled =
                            snapshot.autoRefreshEnabled;
                    service.appliedAutoRefreshSeconds =
                            snapshot.autoRefreshSeconds;
                    service.appliedRefreshAfterTaps =
                            snapshot.refreshAfterTaps;
                } else {
                    service.scheduleForegroundRefresh();
                }
            }
            Log.i(TAG, "direct app behavior for " + packageName + " "
                    + (applied ? "applied" : "queued for retry"));
        };
        if (service != null && service.handler != null) {
            service.handler.postAtFrontOfQueue(apply);
        } else {
            new Thread(apply, "eink-app-behavior").start();
        }
    }

    /** Whole-panel endpoint clean for picker open, layout, and dismissal. A
     * bounded mono-quality update cannot remove colour residue from the glass.
     * The settled request waits for the corresponding frame endpoint, and
     * multiple requests before that endpoint collapse into one panel update. */
    static void refreshOverlayFull(String reason, Rect activityRegion) {
        final String detail = reason == null || reason.isEmpty() ? "overlay" : reason;
        // This control-only RPC does not wait for the waveform. Issue it before
        // the overlay's window mutation so displayd can treat a Color #6
        // full-scene completion as the requested endpoint instead of flashing
        // the exact same pixels a second time. Partial modes still fall through
        // to displayd's explicit settled color-full clean after frame quiet.
        if (HostControl.settledFullRefresh(activityRegion, 700)) {
            Log.i(TAG, "requested full-panel clean for " + detail);
        } else {
            Log.w(TAG, "could not request full-panel clean for " + detail);
        }
    }
    private volatile DisplayMode appliedMode;
    private int appliedReaderRefreshPages = -1;
    private ColorProfile appliedColor;
    private Boolean appliedAutoRefreshEnabled;
    private int appliedAutoRefreshSeconds = -1;
    private Boolean appliedUpdateDelayEnabled;
    private int appliedUpdateDelayMs = -1;
    private Boolean appliedAnimationDetectEnabled;
    private int appliedAnimationAreaPercent = -1;
    private int appliedRefreshAfterTaps = -1;
    private String pendingColorPackage = "";
    private ColorProfile pendingColorProfile = new ColorProfile();
    private Boolean appliedPalmRejection;
    private boolean palmControlAvailable = true;
    private ContentObserver brightnessObserver;
    private ContentObserver marginNotesObserver;
    private ContentObserver penRefreshObserver;
    private BroadcastReceiver standbyReceiver;
    private FileObserver resumeProbeObserver;
    private int frontlightMax = 2047;
    private boolean taskListenerRegistered;
    private boolean screenOff;
    private boolean fastInkActive;
    private String fastInkPackage = "";
    private int fastInkWidth;
    private Rect fastInkBounds = new Rect();
    private boolean publishedFastInkActive;
    private String publishedFastInkPackage = "";
    /** Most-recent first. The visible app is never stored in this queue. */
    private final ArrayDeque<String> retainedBackgroundApps = new ArrayDeque<>();
    private final ForegroundLaunchGrace foregroundLaunchGrace =
            new ForegroundLaunchGrace();
    private final Set<String> homePackages = new HashSet<>();
    /** Last main-process PID observed for a user app. A warm return keeps the
     * same process; a cold launch has no prior identity or a different PID.
     * This is process-lifetime evidence, not an elapsed-time guess. */
    private final java.util.HashMap<String, Integer> observedMainProcessPids =
            new java.util.HashMap<>();
    private String memoryForegroundPackage = "";
    private boolean retentionSeeded;

    private final TaskStackListener taskListener = new TaskStackListener() {
        @Override public void onTaskStackChanged() throws RemoteException {
            scheduleForegroundRefresh();
        }

        @Override public void onTaskCreated(int taskId, ComponentName componentName)
                throws RemoteException {
            // A cold start opens a new task, and onTaskMovedToFront for it
            // arrives before any activity is attached - so its package is
            // known only here. Apply the same bounded launch grace now.
            if (componentName == null) return;
            noteTaskEdge(componentName.getPackageName());
        }

        @Override public void onTaskMovedToFront(ActivityManager.RunningTaskInfo task)
                throws RemoteException {
            // This callback carries a real foreground-task edge before
            // getRunningTasks() necessarily exposes its new top Activity. An
            // anonymous host signal immediately revokes the previous task's
            // cleanup endpoint; the authoritative query below still decides
            // package mode, cold/warm state, and component identity.
            ComponentName movedActivity = task == null ? null : task.topActivity;
            if (movedActivity == null && task != null) movedActivity = task.baseActivity;
            if (movedActivity != null) {
                // Retention enforcement can run while getRunningTasks() still
                // reports the outgoing app. Preserve the package identity from
                // this authoritative edge immediately so a just-launched
                // process can never be force-stopped in that observation gap.
                noteTaskEdge(movedActivity.getPackageName());
            }
            final DisplayMode mode = appliedMode;
            if (mode != null && !HostControl.noteForegroundTransition(mode.wire))
                Log.w(TAG, "could not publish early foreground-task transition");
            // A callback can sit behind another task transition in our worker
            // queue. Applying the package captured in that old callback then
            // overwrites the genuinely current app's profile (observed when
            // Home followed an E-Ink Center dialog). Coalesce both callbacks
            // into one authoritative top-task query at execution time.
            scheduleForegroundRefresh();
        }
    };

    /** A task-front edge for {@code packageName}: protect the incoming process
     * while ActivityTaskManager's authoritative top-task snapshot catches up. */
    private void noteTaskEdge(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        foregroundLaunchGrace.noteMovedToFront(packageName, SystemClock.elapsedRealtimeNanos());
    }

    private final SharedPreferences.OnSharedPreferenceChangeListener modePreferenceListener =
            (preferences, key) -> scheduleForegroundRefresh();

    private final SharedPreferences.OnSharedPreferenceChangeListener tuningPreferenceListener =
            (preferences, key) -> {
                // EinkSettingsActivity pushes the full default tuning live.
                // Force the foreground per-app cadence back on immediately if
                // it overrides that default.
                if (handler == null) return;
                handler.post(() -> {
                    appliedAutoRefreshEnabled = null;
                    appliedAutoRefreshSeconds = -1;
                    appliedUpdateDelayEnabled = null;
                    appliedUpdateDelayMs = -1;
                    appliedAnimationDetectEnabled = null;
                    appliedAnimationAreaPercent = -1;
                    appliedRefreshAfterTaps = -1;
                    scheduleForegroundRefresh();
                });
            };

    private final Runnable colorPreferenceRefresh = this::pollForeground;

    private final SharedPreferences.OnSharedPreferenceChangeListener colorPreferenceListener =
            (preferences, key) -> {
                if (handler == null) return;
                handler.removeCallbacks(colorPreferenceRefresh);
                handler.postDelayed(colorPreferenceRefresh, 80);
            };

    private final SharedPreferences.OnSharedPreferenceChangeListener
            appRetentionPreferenceListener = (preferences, key) -> {
                if (!AppRetentionStore.KEY_BACKGROUND_APP_LIMIT.equals(key)
                        || handler == null) return;
                handler.post(() -> {
                    reconcileBackgroundRestrictions();
                    rebuildAndEnforceAppRetention();
                });
            };

    /** One event-driven repair for a task edge that never became authoritative.
     * This is not a periodic process killer: it exists only while a concrete
     * unresolved TaskMovedToFront candidate is blocking enforcement. */
    private final Runnable appRetentionGraceExpiry = () -> {
        Log.i(TAG, "rechecking background-app budget after launch grace");
        rebuildAndEnforceAppRetention();
    };

    private final Runnable colorPreview = () -> {
        final String packageName = pendingColorPackage;
        ColorProfile profile = pendingColorProfile.copy();
        if (!packageName.equals(currentPackage)) {
            scheduleForegroundRefresh();
            return;
        }
        if (store.profileFor(packageName).monoFlatten)
            profile = profile.flattenedCopy();
        if (HostControl.setColorAdjustment(profile)) {
            appliedColor = profile;
            Log.i(TAG, "previewed colour adjustment for " + packageName);
        } else {
            Log.w(TAG, "could not preview colour adjustment for " + packageName);
        }
    };

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            try {
                pollForeground();
            } catch (Throwable error) {
                Log.w(TAG, "watcher poll failed", error);
            }
            handler.postDelayed(this, POLL_INTERVAL_MS);
        }
    };

    /** Screen state is deliberately renewed. A one-shot SCREEN_OFF broadcast
     *  must never leave the host eligible for suspend after Android or this
     *  service has restarted. */
    private final Runnable sleepHeartbeat = new Runnable() {
        @Override public void run() {
            publishCurrentScreenState();
            navigationGuide.poll();
            handler.postDelayed(this, SLEEP_HEARTBEAT_MS);
        }
    };

    /** The Android controller is intentionally leased. If this heartbeat dies,
     *  rm-inkd clears the host overlay by itself instead of remaining enabled
     *  in whichever app happens to come to the front next. */
    private final Runnable fastInkHeartbeat = new Runnable() {
        @Override public void run() {
            reconcilePenRefresh();
            if ((marginNotesActive() || penRefreshRequested(DisplayModeService.this))
                    && fastInkActive) {
                // Margin Notes publishes explicit frame commits and therefore
                // owns rm-inkd while its transparent canvas is present. Do not
                // let this independent leased predictor steal the session.
                disableFastInk();
                publishFastInkState(false, currentPackage);
            }
            if (fastInkActive && !HostInkController.renew()) {
                Log.w(TAG, "universal fast-ink lease was lost; reconciling foreground");
                fastInkActive = false;
                fastInkPackage = "";
                publishFastInkState(false, currentPackage);
                scheduleForegroundRefresh();
            }
            handler.postDelayed(this, FAST_INK_HEARTBEAT_MS);
        }
    };

    @Override public void onCreate() {
        super.onCreate();
        usageStats = getSystemService(UsageStatsManager.class);
        activityManager = getSystemService(ActivityManager.class);
        packageManager = getPackageManager();
        powerManager = getSystemService(PowerManager.class);
        screenOff = powerManager != null && !powerManager.isInteractive();
        store = new ModeStore(this);
        colorStore = new ColorProfileStore(this);
        tuning = new TuningStore(this);
        appRetention = new AppRetentionStore(this);
        thread = new HandlerThread("eink-watcher");
        thread.start();
        handler = new Handler(thread.getLooper());
        navigationGuide = new NavigationGuide(this, handler);
        activeInstance = this;
        retireLegacyAndroidGrayscale();
        store.registerListener(modePreferenceListener);
        tuning.registerListener(tuningPreferenceListener);
        colorStore.registerListener(colorPreferenceListener);
        appRetention.registerListener(appRetentionPreferenceListener);
        refreshHomePackages();
        registerTaskStackWatcher();
        registerMarginNotesBridge();
        registerPenRefreshBridge();
        grantOwnUsageAccess();
        registerBrightnessBridge();
        registerStandbyBridge();
        registerResumeProbe();
    }

    private void registerTaskStackWatcher() {
        try {
            ActivityTaskManager.getService().registerTaskStackListener(taskListener);
            taskListenerRegistered = true;
            Log.i(TAG, "task-stack display-mode watcher registered");
        } catch (Throwable error) {
            Log.w(TAG, "task-stack callbacks unavailable; watchdog remains active", error);
        }
    }

    private void registerMarginNotesBridge() {
        marginNotesObserver = new ContentObserver(handler) {
            @Override public void onChange(boolean selfChange) {
                scheduleForegroundRefresh();
            }
        };
        try {
            getContentResolver().registerContentObserver(
                    Settings.Secure.getUriFor(MARGIN_NOTES_ACTIVE_SETTING),
                    false, marginNotesObserver);
        } catch (Exception error) {
            Log.w(TAG, "cannot observe margin-note ownership: " + error.getMessage());
        }
    }

    private void registerPenRefreshBridge() {
        try {
            if (Settings.Secure.getString(getContentResolver(),
                    PEN_REFRESH_ACTIVE_SETTING) == null) {
                Settings.Secure.putInt(getContentResolver(),
                        PEN_REFRESH_ACTIVE_SETTING, 0);
            }
        } catch (Throwable error) {
            Log.w(TAG, "cannot initialize pen-refresh navbar state", error);
        }
        penRefreshObserver = new ContentObserver(handler) {
            @Override public void onChange(boolean selfChange) {
                reconcilePenRefresh();
                scheduleForegroundRefresh();
            }
        };
        try {
            getContentResolver().registerContentObserver(
                    Settings.Secure.getUriFor(PEN_REFRESH_ACTIVE_SETTING),
                    false, penRefreshObserver);
        } catch (Exception error) {
            Log.w(TAG, "cannot observe pen-refresh ownership: " + error.getMessage());
        }
    }

    private void reconcilePenRefresh() {
        boolean requested = penRefreshRequested(this);
        if (requested && marginNotesActive()) {
            // The explicit write overlay was selected later and wins.
            Settings.Secure.putInt(getContentResolver(), PEN_REFRESH_ACTIVE_SETTING, 0);
            requested = false;
        }
        final Boolean host = HostInkController.penRefreshEnabled();
        if (host == null || host != requested) {
            if (!HostInkController.setPenRefresh(requested))
                Log.w(TAG, "could not reconcile pen refresh with host");
        }
    }

    private void scheduleForegroundRefresh() {
        if (handler == null) return;
        handler.removeCallbacks(foregroundRefresh);
        handler.removeCallbacks(foregroundRefreshTail);
        handler.post(foregroundRefresh);
        // ActivityTaskManager can announce a task transition just before its
        // running-task snapshot changes. Keep the low-latency immediate pass,
        // then verify once after that short framework-state window. Without
        // this tail, Home could retain E-Ink Center's profile until the
        // 30-second watchdog even though Launcher was already focused.
        handler.postDelayed(foregroundRefreshTail, 250);
    }

    private final Runnable foregroundRefresh = () -> {
        try {
            pollForeground();
        } catch (Throwable error) {
            Log.w(TAG, "foreground refresh failed", error);
        }
    };

    private final Runnable foregroundRefreshTail = () -> {
        try {
            pollForeground();
        } catch (Throwable error) {
            Log.w(TAG, "trailing foreground refresh failed", error);
        }
    };

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        startForeground(NOTIFICATION_ID, buildNotification());
        if (!watcherStarted) {
            watcherStarted = true;
            startWatcher();
        }
        final String action = intent == null ? null : intent.getAction();
        if (NavButtonReceiver.ACTION_FAST_INK.equals(action)) {
            handler.post(() -> {
                if (activeInstance != this) return;
                try {
                    // Resolve the current task on the same worker that applies
                    // its profile; a first press must not use a stale package.
                    pollForeground();
                    final String target = targetPackage();
                    if (screenOff || target.isEmpty() || hasOwnHostInk(this, target)) {
                        Log.w(TAG, "fast ink is unavailable for the current app");
                        return;
                    }
                    if (store.fastInkWidthFor(target) == 0
                            && !setPenRefreshEnabled(this, false)) return;
                    final boolean enabled = store.toggleFastInk(target);
                    applyFastInk(target);
                    Log.i(TAG, "fast ink " + (enabled ? "enabled" : "disabled")
                            + " for " + target);
                } catch (RuntimeException error) {
                    Log.w(TAG, "could not apply fast-ink toggle", error);
                }
            });
        }
        if (NavButtonReceiver.ACTION_QUICK_MODE.equals(action)
                || NavButtonReceiver.ACTION_SHOW_QUICK_MODE.equals(action)) {
            final long requestedAtMs = intent.getLongExtra(
                    EXTRA_OVERLAY_REQUEST_TIME, SystemClock.uptimeMillis());
            handler.post(() -> {
                if (activeInstance != this) return;
                try {
                    pollForeground();
                    if (screenOff) return;
                    if (NavButtonReceiver.ACTION_SHOW_QUICK_MODE.equals(action))
                        QuickModeOverlay.show(this, requestedAtMs);
                    else QuickModeOverlay.toggle(this, requestedAtMs);
                } catch (RuntimeException error) {
                    Log.w(TAG, "could not restore quick-mode overlay", error);
                }
            });
        }
        return START_STICKY;
    }

    private void startWatcher() {
        // Process start, BOOT_COMPLETED and a navbar recovery can arrive close
        // together. Re-arm tuning and polling only once per service lifetime.
        handler.removeCallbacks(poll);
        handler.removeCallbacks(sleepHeartbeat);
        handler.post(sleepHeartbeat);
        handler.removeCallbacks(fastInkHeartbeat);
        handler.post(fastInkHeartbeat);
        // The host keeps tuning in a volatile /run file, so re-arm it from the
        // saved settings after a (re)boot, and align the frontlight with the
        // platform brightness setting once at startup.
        handler.post(() -> {
            if (!HostControl.setTuning(tuning.toParams()))
                Log.w(TAG, "could not re-arm saved display tuning");
            // The global re-arm above intentionally restores the persistent
            // base. Reconcile the currently visible app afterward so its
            // optional cadence is the final value on the host.
            appliedAutoRefreshEnabled = null;
            appliedAutoRefreshSeconds = -1;
            appliedUpdateDelayEnabled = null;
            appliedUpdateDelayMs = -1;
            appliedAnimationDetectEnabled = null;
            appliedAnimationAreaPercent = -1;
            appliedRefreshAfterTaps = -1;
            loadFrontlightMax();
            forwardBrightness();
        });
        handler.post(poll);
    }

    /**
     * Grant this app the usage-stats appop itself. PACKAGE_USAGE_STATS has the
     * "appop" protection level, so being a privileged platform-signed app is not
     * enough — without the op the UsageStats fallback returns nothing and the
     * user would have to visit Settings by hand. Holding
     * MANAGE_APP_OPS_MODES we can simply set it, which is what makes the watcher
     * work out of the box.
     */
    private void grantOwnUsageAccess() {
        try {
            AppOpsManager appOps = getSystemService(AppOpsManager.class);
            if (appOps == null) return;
            appOps.setMode(AppOpsManager.OPSTR_GET_USAGE_STATS, Process.myUid(),
                    getPackageName(), AppOpsManager.MODE_ALLOWED);
        } catch (Throwable error) {
            // Not fatal: getRunningTasks is the primary source.
            Log.w(TAG, "could not self-grant usage access: " + error.getMessage());
        }
    }

    /** Forward native brightness-slider changes to the host frontlight so the
     *  standard Android control actually dims the panel. */
    private void registerBrightnessBridge() {
        brightnessObserver = new ContentObserver(handler) {
            @Override public void onChange(boolean selfChange) {
                forwardBrightness();
            }
        };
        try {
            getContentResolver().registerContentObserver(
                    Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS),
                    false, brightnessObserver);
        } catch (Exception error) {
            Log.w(TAG, "cannot observe brightness: " + error.getMessage());
        }
    }

    /** Publish screen-off/on edges promptly; the heartbeat above closes races
     *  around service and container restarts. The host owns panel quiescence
     *  and the final wake-lock release, so Android never races displayd here. */
    private void registerStandbyBridge() {
        standbyReceiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                final boolean off = Intent.ACTION_SCREEN_OFF.equals(intent.getAction());
                screenOff = off;
                // SCREEN_OFF can make ActivityManager freeze this process as
                // soon as onReceive returns. Keeping the broadcast pending
                // until the handler publishes the edge closes the race where
                // the host stayed "screen on" and left rm-inkd consuming pen
                // input for the complete standby interval. The five-second
                // heartbeat remains the lease renewal and crash fallback.
                final BroadcastReceiver.PendingResult pending = goAsync();
                handler.postAtFrontOfQueue(() -> {
                    try {
                        publishScreenState(off);
                        if (off) {
                            QuickModeOverlay.dismissSilently();
                            navigationGuide.hide();
                            disableFastInk();
                        } else {
                            scheduleForegroundRefresh();
                        }
                    } finally {
                        pending.finish();
                    }
                });
            }
        };
        final IntentFilter filter = new IntentFilter();
        filter.addAction(Intent.ACTION_SCREEN_OFF);
        filter.addAction(Intent.ACTION_SCREEN_ON);
        registerReceiver(standbyReceiver, filter);
    }

    private void publishCurrentScreenState() {
        // Missing PowerManager is treated as screen-on, which is the safe
        // state: sleepd will retain its wake lock.
        screenOff = powerManager != null && !powerManager.isInteractive();
        publishScreenState(screenOff);
    }

    /** Whole-machine suspend freezes Handler uptime, so the five-second lease
     *  heartbeat cannot by itself answer promptly after resume. sleepd writes
     *  this host-owned probe after every resume; watching the bind-mounted
     *  directory survives atomic file replacement and immediately republishes
     *  the authoritative PowerManager state. The heartbeat remains the
     *  fail-closed fallback if inotify or this process is unavailable. */
    private void registerResumeProbe() {
        resumeProbeObserver = new FileObserver(HOST_RUNTIME_DIR,
                FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO | FileObserver.CREATE) {
            @Override public void onEvent(int event, String path) {
                if (NavigationGuide.NOTICE.equals(path) && handler != null) {
                    handler.post(() -> navigationGuide.poll());
                    return;
                }
                if (!HOST_RESUME_PROBE.equals(path) || handler == null) return;
                handler.postAtFrontOfQueue(() -> {
                    publishCurrentScreenState();
                    Log.i(TAG, "republished screen lease for host resume probe");
                });
            }
        };
        try {
            resumeProbeObserver.startWatching();
        } catch (Throwable error) {
            resumeProbeObserver = null;
            Log.w(TAG, "host resume-probe observer unavailable; heartbeat remains active", error);
        }
    }

    private void publishScreenState(boolean off) {
        if (!HostControl.setScreenOff(off))
            Log.w(TAG, "could not publish screen-" + (off ? "off" : "on") + " state");
    }

    private void loadFrontlightMax() {
        final JSONObject level = HostControl.getBrightness();
        if (level != null) frontlightMax = Math.max(1, level.optInt("max", frontlightMax));
    }

    private void forwardBrightness() {
        int platform;
        try {
            platform = Settings.System.getInt(getContentResolver(),
                    Settings.System.SCREEN_BRIGHTNESS);
        } catch (Settings.SettingNotFoundException missing) {
            return;
        }
        final int level = Math.round(Math.max(0, Math.min(255, platform)) / 255f * frontlightMax);
        if (!HostControl.setBrightness(level))
            Log.w(TAG, "frontlight follow failed for brightness " + platform);
    }

    private Notification buildNotification() {
        NotificationManager manager = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(
                CHANNEL, "E-Ink display modes", NotificationManager.IMPORTANCE_MIN);
        channel.setShowBadge(false);
        manager.createNotificationChannel(channel);
        return new Notification.Builder(this, CHANNEL)
                .setContentTitle("E-Ink Center")
                .setContentText("Applying per-app display modes")
                .setSmallIcon(android.R.drawable.ic_menu_view)
                .setOngoing(true)
                .build();
    }

    /** Top task from the task stack; null when unavailable. */
    private ActivityManager.RunningTaskInfo topTaskFromTasks() {
        if (activityManager == null) return null;
        try {
            final List<ActivityManager.RunningTaskInfo> tasks =
                    activityManager.getRunningTasks(1);
            if (tasks == null || tasks.isEmpty()) return null;
            return tasks.get(0);
        } catch (Throwable error) {
            Log.w(TAG, "getRunningTasks unavailable: " + error.getMessage());
        }
        return null;
    }

    /** Top package from the task stack; null when unavailable. */
    private String topFromTasks() {
        final ActivityManager.RunningTaskInfo task = topTaskFromTasks();
        if (task == null) return null;
        if (task.topActivity != null) return task.topActivity.getPackageName();
        return task.baseActivity == null ? null : task.baseActivity.getPackageName();
    }

    /** Top package from usage events; the fallback when the task stack is not
     *  readable. Requires the usage-stats appop granted in onCreate. */
    private String topFromUsage() {
        if (usageStats == null) return null;
        final long now = System.currentTimeMillis();
        final UsageEvents events = usageStats.queryEvents(now - LOOKBACK_MS, now);
        final UsageEvents.Event event = new UsageEvents.Event();
        String top = null;
        while (events.hasNextEvent()) {
            events.getNextEvent(event);
            if (event.getEventType() == UsageEvents.Event.MOVE_TO_FOREGROUND
                    || event.getEventType() == UsageEvents.Event.ACTIVITY_RESUMED) {
                top = event.getPackageName();
            }
        }
        return top;
    }

    /** Cache every HOME handler, not merely the current default. A launcher
     * must be a valid foreground boundary but can never be a force-stop
     * candidate. */
    private void refreshHomePackages() {
        homePackages.clear();
        if (packageManager == null) return;
        final Intent home = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_HOME);
        try {
            final List<ResolveInfo> resolved = packageManager.queryIntentActivities(
                    home, PackageManager.MATCH_DEFAULT_ONLY);
            for (ResolveInfo info : resolved) {
                if (info.activityInfo != null && info.activityInfo.packageName != null)
                    homePackages.add(info.activityInfo.packageName);
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not enumerate Home packages", error);
        }
    }

    /** Identifies launcher-visible packages. The stricter retirement-boundary
     * check below additionally filters system activities opened for a result. */
    private boolean isAppBoundary(String packageName) {
        if (packageName == null || packageName.isEmpty()) return false;
        if (homePackages.contains(packageName)) return true;
        try {
            return packageManager != null
                    && packageManager.getLaunchIntentForPackage(packageName) != null;
        } catch (Throwable error) {
            return false;
        }
    }

    /** Only ordinary, independently-UIDed user installations participate.
     * forceStopPackage kills every process sharing the target UID, so system,
     * persistent, shared-UID, and preinstalled packages are rejected by
     * construction rather than maintained as an error-prone name allowlist. */
    private boolean isManagedUserApp(String packageName) {
        if (!isAppBoundary(packageName) || packageManager == null) return false;
        if (homePackages.contains(packageName) || isSelectedInputMethod(packageName))
            return false;
        try {
            final ApplicationInfo application = packageManager.getApplicationInfo(
                    packageName, PackageManager.MATCH_DISABLED_COMPONENTS);
            if (UserHandle.getAppId(application.uid) < Process.FIRST_APPLICATION_UID)
                return false;
            if ((application.flags & (ApplicationInfo.FLAG_SYSTEM
                    | ApplicationInfo.FLAG_PERSISTENT)) != 0) return false;
            final String[] packages = packageManager.getPackagesForUid(application.uid);
            return packages != null && packages.length == 1
                    && packageName.equals(packages[0]);
        } catch (PackageManager.NameNotFoundException absent) {
            return false;
        } catch (Throwable error) {
            Log.w(TAG, "could not classify memory-policy package " + packageName, error);
            return false;
        }
    }

    /** Only Home, E-Ink Center's explicit settings surface, or another
     * managed user app commits a memory-policy transition. A system activity
     * opened for a result (document picker, permission UI, account chooser)
     * may itself have a launcher entry; treating it as a boundary would
     * force-stop the caller before that result can be returned. */
    private boolean isRetentionBoundary(String packageName) {
        return packageName != null && (homePackages.contains(packageName)
                || getPackageName().equals(packageName)
                || isManagedUserApp(packageName));
    }

    /** Current PID of the package's default process, if ActivityManager can
     * observe it. The pkgList fallback covers apps whose manifest gives that
     * process a custom name while still avoiding an unrelated helper process
     * whenever the default process is present. */
    private Integer mainProcessPid(String packageName) {
        if (activityManager == null || packageName == null) return null;
        String expectedProcess = packageName;
        try {
            if (packageManager != null) {
                final ApplicationInfo application = packageManager.getApplicationInfo(
                        packageName, PackageManager.MATCH_DISABLED_COMPONENTS);
                if (application.processName != null && !application.processName.isEmpty())
                    expectedProcess = application.processName;
            }
        } catch (Throwable ignored) {
            // Package classification already handles a disappearing app. The
            // conventional package-name process remains a safe best effort.
        }
        Integer packageFallback = null;
        try {
            final List<ActivityManager.RunningAppProcessInfo> processes =
                    activityManager.getRunningAppProcesses();
            if (processes == null) return null;
            for (ActivityManager.RunningAppProcessInfo process : processes) {
                if (expectedProcess.equals(process.processName)) return process.pid;
                if (packageFallback != null || process.pkgList == null) continue;
                for (String member : process.pkgList) {
                    if (packageName.equals(member)) {
                        packageFallback = process.pid;
                        break;
                    }
                }
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not identify process for " + packageName, error);
        }
        return packageFallback;
    }

    private boolean isSelectedInputMethod(String packageName) {
        try {
            final String flattened = Settings.Secure.getString(
                    getContentResolver(), Settings.Secure.DEFAULT_INPUT_METHOD);
            final ComponentName inputMethod = flattened == null
                    ? null : ComponentName.unflattenFromString(flattened);
            return inputMethod != null && packageName.equals(inputMethod.getPackageName());
        } catch (Throwable error) {
            // Failing closed here means preserving one extra process, which is
            // preferable to force-stopping the keyboard while it is in use.
            Log.w(TAG, "could not classify selected input method", error);
            return true;
        }
    }

    /** Update the MRU when a stable app or Home becomes foreground. The
     * currently visible package is removed before enforcement and checked
     * again against the live task stack immediately before every force-stop. */
    private void applyAppRetention(String top) {
        if (!isRetentionBoundary(top)) return;
        if (!retentionSeeded) {
            memoryForegroundPackage = top;
            rebuildAppRetention(top);
            retentionSeeded = true;
            enforceAppRetention(top);
            return;
        }
        if (top.equals(memoryForegroundPackage)) {
            // A watchdog or trailing task sample must be able to reclaim a
            // failed launch after its bounded grace expires.
            enforceAppRetention(top);
            return;
        }

        final String outgoing = memoryForegroundPackage;
        memoryForegroundPackage = top;
        // Reconcile with the actual process list on every confirmed task edge.
        // Coalesced TaskStackListener callbacks can otherwise make a very
        // short-lived A -> B -> C sequence skip A or B in the in-memory MRU.
        rebuildAppRetention(top);
        if (isManagedUserApp(outgoing)) {
            retainedBackgroundApps.remove(outgoing);
            retainedBackgroundApps.addFirst(outgoing);
        }
        enforceAppRetention(top);
    }

    /** Reconstruct the budget after service restart or a settings change.
     * Recent-task order is used only for packages that demonstrably still own
     * a process, so an old card is never force-stopped merely for existing. */
    private void rebuildAndEnforceAppRetention() {
        String top = topFromTasks();
        if (top == null) top = memoryForegroundPackage;
        if (isRetentionBoundary(top)) memoryForegroundPackage = top;
        rebuildAppRetention(top);
        retentionSeeded = true;
        enforceAppRetention(top);
    }

    private void rebuildAppRetention(String protectedTop) {
        retainedBackgroundApps.clear();
        if (activityManager == null) return;

        final LinkedHashSet<String> running = new LinkedHashSet<>();
        try {
            final List<ActivityManager.RunningAppProcessInfo> processes =
                    activityManager.getRunningAppProcesses();
            if (processes != null) {
                for (ActivityManager.RunningAppProcessInfo process : processes) {
                    if (process.pkgList == null) continue;
                    for (String packageName : process.pkgList) {
                        if (!packageName.equals(protectedTop)
                                && isManagedUserApp(packageName)) running.add(packageName);
                    }
                }
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not enumerate running apps for memory policy", error);
        }

        try {
            final List<ActivityManager.RecentTaskInfo> recent = activityManager.getRecentTasks(
                    64, ActivityManager.RECENT_IGNORE_UNAVAILABLE);
            if (recent != null) {
                for (ActivityManager.RecentTaskInfo task : recent) {
                    final String packageName = recentTaskPackage(task);
                    if (packageName != null && running.remove(packageName))
                        retainedBackgroundApps.addLast(packageName);
                }
            }
        } catch (Throwable error) {
            Log.w(TAG, "recent-task order unavailable for memory policy", error);
        }
        for (String packageName : running) retainedBackgroundApps.addLast(packageName);
        Log.i(TAG, "rebuilt background-app MRU with " + retainedBackgroundApps.size()
                + " running candidate(s)");
    }

    private static String recentTaskPackage(ActivityManager.RecentTaskInfo task) {
        ComponentName component = task.topActivity;
        if (component == null) component = task.origActivity;
        if (component == null && task.baseIntent != null)
            component = task.baseIntent.getComponent();
        return component == null ? null : component.getPackageName();
    }

    private void enforceAppRetention(String protectedTop) {
        if (activityManager == null || appRetention == null) return;
        final int limit = appRetention.backgroundAppLimit();
        final java.util.ArrayDeque<String> graced = new java.util.ArrayDeque<>();
        long earliestGraceDeadlineNs = Long.MAX_VALUE;
        while (retainedBackgroundApps.size() + graced.size() > limit
                && !retainedBackgroundApps.isEmpty()) {
            final String candidate = retainedBackgroundApps.removeLast();
            final String liveTop = topFromTasks();
            if (candidate.equals(protectedTop)) {
                continue;
            }
            if (candidate.equals(liveTop)) {
                // The authoritative task changed during this pass. Put the
                // candidate back and let applyForeground record the transition;
                // mutating memoryForegroundPackage here used to lose the real
                // outgoing app from the MRU entirely.
                retainedBackgroundApps.addLast(candidate);
                restoreGracedApps(graced);
                scheduleAppRetentionGraceExpiry(earliestGraceDeadlineNs);
                scheduleForegroundRefresh();
                return;
            }
            if (!isManagedUserApp(candidate)) continue;
            final long nowNs = SystemClock.elapsedRealtimeNanos();
            final long remainingGraceNs = foregroundLaunchGrace.remainingNs(candidate, nowNs);
            if (remainingGraceNs > 0) {
                // The task-stack sample can lag a new launch; force-stop may
                // not. Only a still-unresolved incoming task edge is protected;
                // confirmed foreground apps are reclaimable immediately.
                earliestGraceDeadlineNs = Math.min(
                        earliestGraceDeadlineNs, nowNs + remainingGraceNs);
                graced.addFirst(candidate);
                continue;
            }
            try {
                activityManager.forceStopPackage(candidate);
                observedMainProcessPids.remove(candidate);
                Log.i(TAG, "force-stopped background app " + candidate
                        + " (keep " + limit + ")");
                // Under "None" the promise is that a switched-away app costs
                // nothing. A force-stop alone does not keep it: jobs, alarms
                // and sticky services respawn its processes within minutes,
                // and a background service can stay resident while "stopped".
                // Restricting background execution is what the system's own
                // "Restrict background" toggle does; it is lifted when the
                // budget grows.
                if (limit == 0) restrictBackground(candidate, true);
            } catch (Throwable error) {
                // Retain it in the queue so the next real transition retries,
                // but do not spin forever on one package in this pass.
                retainedBackgroundApps.addLast(candidate);
                Log.w(TAG, "could not enforce background-app budget for " + candidate, error);
                break;
            }
        }
        restoreGracedApps(graced);
        scheduleAppRetentionGraceExpiry(earliestGraceDeadlineNs);
    }

    private void restrictBackground(String packageName, boolean restrict) {
        try {
            final int uid = getPackageManager().getPackageUid(packageName, 0);
            final AppOpsManager ops = getSystemService(AppOpsManager.class);
            if (ops == null) return;
            ops.setMode(AppOpsManager.OP_RUN_ANY_IN_BACKGROUND, uid, packageName,
                    restrict ? AppOpsManager.MODE_IGNORED : AppOpsManager.MODE_ALLOWED);
            appRetention.setRestricted(packageName, restrict);
            Log.i(TAG, (restrict ? "restricted" : "unrestricted")
                    + " background work for " + packageName);
        } catch (Throwable error) {
            Log.w(TAG, "could not change background restriction for " + packageName, error);
        }
    }

    /** A budget above zero means the user wants apps kept warm again; give
     * back the background execution the "None" budget took away. */
    private void reconcileBackgroundRestrictions() {
        if (appRetention == null || appRetention.backgroundAppLimit() == 0) return;
        for (String packageName : appRetention.restrictedPackages())
            restrictBackground(packageName, false);
    }

    private void restoreGracedApps(java.util.ArrayDeque<String> graced) {
        for (java.util.Iterator<String> it = graced.descendingIterator(); it.hasNext();)
            retainedBackgroundApps.addFirst(it.next());
    }

    private void scheduleAppRetentionGraceExpiry(long deadlineNs) {
        if (handler == null) return;
        handler.removeCallbacks(appRetentionGraceExpiry);
        if (deadlineNs == Long.MAX_VALUE) return;
        final long remainingNs = Math.max(0,
                deadlineNs - SystemClock.elapsedRealtimeNanos());
        final long delayMs = Math.max(1, (remainingNs + 999_999L) / 1_000_000L);
        handler.postDelayed(appRetentionGraceExpiry, delayMs);
    }

    private void pollForeground() {
        final ActivityManager.RunningTaskInfo task = topTaskFromTasks();
        final ComponentName component = task == null ? null : task.topActivity;
        String top = component == null ? null : component.getPackageName();
        if (top == null && task != null && task.baseActivity != null)
            top = task.baseActivity.getPackageName();
        if (top == null) top = topFromUsage();
        if (top == null) return;
        applyForeground(top, component == null ? "" : component.flattenToShortString());
    }

    private void applyForeground(String top, String topActivity) {
        // getRunningTasks has now confirmed the package. Its launch edge no
        // longer needs protection and must not become a blanket "recently
        // foreground" exemption when this app moves to the background.
        foregroundLaunchGrace.resolveTop(top);
        final boolean packageChanged = !top.equals(currentPackage);
        final boolean componentChanged = !packageChanged && !topActivity.isEmpty()
                && !topActivity.equals(currentActivity);
        final boolean managedUserApp = isManagedUserApp(top);
        final boolean retainedWarm = retainedBackgroundApps.contains(top);
        final Integer previousPid = observedMainProcessPids.get(top);
        final Integer currentPid = managedUserApp ? mainProcessPid(top) : null;
        final boolean processRestarted = currentPid != null && previousPid != null
                && !currentPid.equals(previousPid);
        final boolean foregroundLaunchEdge = packageChanged || processRestarted;
        final boolean foregroundComponentEdge = componentChanged
                && !foregroundLaunchEdge;
        // A retained queue entry is useful when process enumeration is briefly
        // unavailable. A changed observed PID is stronger evidence and always
        // means the old process did not survive.
        final boolean coldStart = (packageChanged || processRestarted) && managedUserApp
                && (processRestarted || (previousPid == null && !retainedWarm)
                    || (currentPid == null && !retainedWarm));
        if (currentPid != null) observedMainProcessPids.put(top, currentPid);
        QuickModeOverlay.dismissIfTargetChanged(top);
        applyAppRetention(top);
        // Re-read the choice every tick rather than only on a package change:
        // editing the mode of the app that is already in the foreground must
        // take effect too, otherwise tapping a mode appears to do nothing until
        // the user switches apps.
        final DisplayProfile profile = store.profileFor(top);
        final DisplayMode mode = profile.mode;
        final ColorProfile savedColor = colorStore.profileFor(top);
        final ColorProfile color = profile.monoFlatten
                ? savedColor.flattenedCopy() : savedColor;
        final boolean palm = profile.palmRejection;
        currentPackage = top;
        if (!topActivity.isEmpty() || packageChanged) currentActivity = topActivity;
        if (!top.equals(getPackageName())) lastAppPackage = top;
        // Re-read the choice every tick rather than only on a package change, so
        // editing the mode of the app already in the foreground takes effect;
        // but only push when it actually differs, or we would signal the display
        // daemon on every poll.
        if (foregroundLaunchEdge || foregroundComponentEdge || mode != appliedMode
                || profile.readerRefreshPages != appliedReaderRefreshPages) {
            if (HostControl.setForegroundMode(mode.wire, coldStart,
                    foregroundLaunchEdge, foregroundComponentEdge,
                    profile.readerRefreshPages)) {
                appliedMode = mode;
                appliedReaderRefreshPages = profile.readerRefreshPages;
                Log.i(TAG, "applied " + mode.wire + " for " + top
                        + " reader_pages=" + profile.readerRefreshPages
                        + (foregroundLaunchEdge
                            ? (coldStart ? " (cold process)"
                                : " (warm process)")
                            : foregroundComponentEdge ? " (component edge)" : ""));
            }
        }
        if (packageChanged || !color.equals(appliedColor)) {
            if (HostControl.setColorAdjustment(color)) {
                appliedColor = color;
                Log.i(TAG, "applied colour adjustment for " + top);
            }
        }
        if (packageChanged || appliedAutoRefreshEnabled == null
                || appliedAutoRefreshEnabled != profile.autoRefreshEnabled
                || appliedAutoRefreshSeconds != profile.autoRefreshSeconds
                || appliedUpdateDelayEnabled == null
                || appliedUpdateDelayEnabled != profile.updateDelayEnabled
                || appliedUpdateDelayMs != profile.updateDelayMs
                || appliedAnimationDetectEnabled == null
                || appliedAnimationDetectEnabled != profile.animationDetectEnabled
                || appliedAnimationAreaPercent != profile.animationAreaPercent
                || appliedRefreshAfterTaps != profile.refreshAfterTaps) {
            if (HostControl.setAppBehavior(profile)) {
                appliedAutoRefreshEnabled = profile.autoRefreshEnabled;
                appliedAutoRefreshSeconds = profile.autoRefreshSeconds;
                appliedUpdateDelayEnabled = profile.updateDelayEnabled;
                appliedUpdateDelayMs = profile.updateDelayMs;
                appliedAnimationDetectEnabled = profile.animationDetectEnabled;
                appliedAnimationAreaPercent = profile.animationAreaPercent;
                appliedRefreshAfterTaps = profile.refreshAfterTaps;
                Log.i(TAG, "app behavior for " + top + ": delay="
                        + (profile.updateDelayEnabled
                            ? profile.updateDelayMs + "ms" : "off")
                        + " automatic="
                        + (profile.autoRefreshEnabled
                            ? profile.autoRefreshSeconds + "s" : "off")
                        + " animation="
                        + (profile.animationDetectEnabled
                            ? profile.animationAreaPercent + "%" : "off")
                        + " taps=" + profile.refreshAfterTaps);
            }
        }
        // Palm rejection is a controller-wide setting, so it is re-asserted per
        // foreground app rather than being owned by any one of them. An older
        // host without the RPC would otherwise be retried on every poll, so the
        // capability is latched off after the first refusal.
        if (palmControlAvailable && (appliedPalmRejection == null || appliedPalmRejection != palm)) {
            if (HostControl.setPalmRejection(palm)) {
                appliedPalmRejection = palm;
                Log.i(TAG, "palm rejection " + (palm ? "on" : "off") + " for " + top);
            } else {
                palmControlAvailable = false;
                Log.w(TAG, "host does not support palm-rejection control; leaving it alone");
            }
        }
        applyFastInk(top);
    }

    private static final String LEGACY_GRAYSCALE_ENABLED =
            "accessibility_display_daltonizer_enabled";

    static boolean isMonochrome(DisplayMode mode) {
        return mode == DisplayMode.MONO_FAST || mode == DisplayMode.MONO_QUALITY;
    }

    /** Android's process-global accessibility matrix is not used for
     * monochrome profiles. That state survives the app and container, so a
     * color app could compose its launch frame through a stale gray matrix and
     * remain muted until another invalidation. Mono conversion belongs in the
     * host's per-frame copy path, where it is scoped to the selected waveform.
     * Retire a stale upgrade value once; this build never enables it. */
    private void retireLegacyAndroidGrayscale() {
        try {
            if (Settings.Secure.getInt(getContentResolver(),
                    LEGACY_GRAYSCALE_ENABLED, 0) == 0) return;
            if (Settings.Secure.putInt(getContentResolver(),
                    LEGACY_GRAYSCALE_ENABLED, 0)) {
                Log.i(TAG, "retired stale Android grayscale override");
            } else {
                Log.w(TAG, "could not retire stale Android grayscale override");
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not retire stale Android grayscale override", error);
        }
    }

    static boolean hasOwnHostInk(Context context, String packageName) {
        if ("com.remarkable.android".equals(packageName)) return true;
        return ("com.remarkable.inkpad".equals(packageName)
                || "com.remarkable.marginnotes".equals(packageName))
                && HostInkAccess.supportsNativeInk(context, packageName);
    }

    private boolean marginNotesActive() {
        return Settings.Secure.getInt(getContentResolver(),
                MARGIN_NOTES_ACTIVE_SETTING, 0) != 0;
    }

    /** Content area in physical panel coordinates. The host sees the complete
     *  target marker range, while an app does not own status/navigation-bar
     *  pixels; clipping them prevents a speculative line crossing system UI. */
    private Rect currentContentBounds() {
        Rect panel = null;
        try {
            final WindowManager windows = getSystemService(WindowManager.class);
            if (windows == null) throw new IllegalStateException("window service unavailable");
            final WindowMetrics metrics = windows.getMaximumWindowMetrics();
            panel = new Rect(metrics.getBounds());
            final Rect result = new Rect(panel);
            final Insets insets = metrics.getWindowInsets().getInsetsIgnoringVisibility(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            result.left += insets.left;
            result.top += insets.top;
            result.right -= insets.right;
            result.bottom -= insets.bottom;
            if (!result.intersect(panel)) result.setEmpty();
            return result;
        } catch (Throwable error) {
            Log.w(TAG, "could not resolve app content bounds; using full panel", error);
            if (panel != null) return panel;
            final android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
            return new Rect(0, 0, metrics.widthPixels, metrics.heightPixels);
        }
    }

    private void applyFastInk(String packageName) {
        final int requestedWidth = screenOff || marginNotesActive()
                || penRefreshRequested(this)
                || packageName.equals(getPackageName())
                || hasOwnHostInk(this, packageName) ? 0 : store.profileFor(packageName).fastInkWidth;
        final Rect requestedBounds = currentContentBounds();
        if (requestedWidth <= 0 || requestedBounds.isEmpty()) {
            disableFastInk();
            publishFastInkState(false, packageName);
            return;
        }
        if (fastInkActive && packageName.equals(fastInkPackage)
                && requestedWidth == fastInkWidth && requestedBounds.equals(fastInkBounds)) {
            publishFastInkState(true, packageName);
            return;
        }
        if (fastInkActive) disableFastInk();
        if (HostInkController.enable(requestedBounds, requestedWidth)) {
            fastInkActive = true;
            fastInkPackage = packageName;
            fastInkWidth = requestedWidth;
            fastInkBounds = new Rect(requestedBounds);
            publishFastInkState(true, packageName);
            Log.i(TAG, "universal fast ink on for " + packageName
                    + " (width " + requestedWidth + ", bounds " + requestedBounds + ")");
        } else {
            publishFastInkState(false, packageName);
        }
    }

    private void disableFastInk() {
        if (!fastInkActive) return;
        // A newer explicit InkPad session may have taken ownership between the
        // task-stack callback and this request. rm-inkd rejects that stale
        // disable; either way our local lease is no longer active.
        if (!HostInkController.disable())
            Log.w(TAG, "universal fast ink was already replaced or unavailable");
        fastInkActive = false;
        fastInkPackage = "";
        fastInkWidth = 0;
        fastInkBounds.setEmpty();
    }

    private void publishFastInkState(boolean active, String packageName) {
        final String valuePackage = packageName == null ? "" : packageName;
        if (publishedFastInkActive == active
                && publishedFastInkPackage.equals(valuePackage)) return;
        publishedFastInkActive = active;
        publishedFastInkPackage = valuePackage;
        try {
            Settings.Secure.putInt(getContentResolver(), FAST_INK_ACTIVE_SETTING,
                    active ? 1 : 0);
            Settings.Secure.putString(getContentResolver(), FAST_INK_PACKAGE_SETTING,
                    valuePackage);
        } catch (Throwable error) {
            Log.w(TAG, "could not publish navbar fast-ink state", error);
        }
    }

    @Override public void onDestroy() {
        if (activeInstance == this) activeInstance = null;
        navigationGuide.stop();
        QuickModeOverlay.dismissSilently();
        handler.removeCallbacks(poll);
        handler.removeCallbacks(foregroundRefresh);
        handler.removeCallbacks(foregroundRefreshTail);
        handler.removeCallbacks(appRetentionGraceExpiry);
        handler.removeCallbacks(sleepHeartbeat);
        handler.removeCallbacks(fastInkHeartbeat);
        handler.removeCallbacks(colorPreferenceRefresh);
        handler.removeCallbacks(colorPreview);
        disableFastInk();
        publishFastInkState(false, currentPackage);
        store.unregisterListener(modePreferenceListener);
        tuning.unregisterListener(tuningPreferenceListener);
        colorStore.unregisterListener(colorPreferenceListener);
        appRetention.unregisterListener(appRetentionPreferenceListener);
        if (taskListenerRegistered) {
            try {
                ActivityTaskManager.getService().unregisterTaskStackListener(taskListener);
            } catch (Throwable error) {
                Log.w(TAG, "could not unregister task-stack watcher", error);
            }
        }
        if (brightnessObserver != null) {
            try {
                getContentResolver().unregisterContentObserver(brightnessObserver);
            } catch (Exception ignored) {
                // Already gone; nothing to do.
            }
        }
        if (marginNotesObserver != null) {
            try {
                getContentResolver().unregisterContentObserver(marginNotesObserver);
            } catch (Exception ignored) {
                // Already gone.
            }
            marginNotesObserver = null;
        }
        if (penRefreshObserver != null) {
            try {
                getContentResolver().unregisterContentObserver(penRefreshObserver);
            } catch (Exception ignored) {
                // Already gone.
            }
            penRefreshObserver = null;
        }
        if (standbyReceiver != null) {
            try {
                unregisterReceiver(standbyReceiver);
            } catch (Exception ignored) {
                // Already gone; nothing to do.
            }
        }
        if (resumeProbeObserver != null) {
            resumeProbeObserver.stopWatching();
            resumeProbeObserver = null;
        }
        thread.quitSafely();
        // Leave the last mode in place; nothing here reverts the host, so a
        // stopped watcher does not surprise the user with a mode flip.
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) {
        return null;
    }
}
