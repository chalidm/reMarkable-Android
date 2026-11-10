// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Dialog;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.GridLayout;
import android.widget.LinearLayout;
import android.widget.Space;
import android.widget.TextView;

/**
 * Task-less waveform picker shown above the current app.
 *
 * A translucent Activity is deliberately not used. Besides the normal
 * Activity/task transition, it would briefly make E-Ink Center the top app
 * and force SurfaceFlinger to compose a transparent full-screen surface. Apps
 * that update their own task could then move back to the
 * front and pause/finish the picker while its slow panel frame was still in
 * flight. This window is owned by the already-running foreground service and
 * never enters the task stack, so the target app and its waveform stay stable.
 * Its surface is only the bottom sheet's height, keeping both Android
 * composition work and panel damage bounded.
 *
 * The sheet is one fixed height on all three tabs (Mode, Colour, Refresh).
 * It used to resize per tab, and every switch then had to clean the union of
 * the old and new bands; a constant window removes that class of clean.
 */
final class QuickModeOverlay {
    private static final String TAG = "EinkQuickMode";
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final int TAB_MODES = 0;
    private static final int TAB_COLOR = 1;
    private static final int TAB_REFRESH = 2;

    private static Dialog dialog;
    private static Dialog refreshHelp;
    private static final Rect refreshHelpRegion = new Rect();
    private static String targetPackage = "";
    private static boolean selectionInFlight;
    private static String dismissReason = "close";
    private static long dismissRequestedAtMs;
    private static boolean cleanAfterDismiss = true;
    private static final Rect activeRegion = new Rect();

    private QuickModeOverlay() {}

    static boolean isShowing() {
        final Dialog current = dialog;
        return current != null && current.isShowing();
    }

    static void toggle(Context context, long requestedAtMs) {
        runOnMain(() -> {
            if (isShowing()) dismissOnMain(
                    dialog, "toggle close", requestedAtMs, true);
            else showOnMain(context.getApplicationContext(), requestedAtMs);
        });
    }

    static void show(Context context, long requestedAtMs) {
        runOnMain(() -> showOnMain(context.getApplicationContext(), requestedAtMs));
    }

    static void dismiss() {
        final long requestedAtMs = SystemClock.uptimeMillis();
        runOnMain(() -> dismissOnMain(dialog, "close", requestedAtMs, true));
    }

    /** Screen-off and service teardown replace the panel through another owner. */
    static void dismissSilently() {
        runOnMain(() -> dismissOnMain(
                dialog, "host-owned close", SystemClock.uptimeMillis(), false));
    }

    /** The caller is about to issue its own refresh. Avoid two panel flashes. */
    static boolean dismissForExternalRefresh() {
        final boolean wasShowing = isShowing();
        final Runnable dismiss = () -> dismissOnMain(
                dialog, "external refresh close", SystemClock.uptimeMillis(), false);
        if (Looper.myLooper() == Looper.getMainLooper()) dismiss.run();
        else MAIN.post(dismiss);
        return wasShowing;
    }

    /** A real task switch supersedes the package this sheet edits. */
    static void dismissIfTargetChanged(String foregroundPackage) {
        if (foregroundPackage == null || foregroundPackage.isEmpty()) return;
        runOnMain(() -> {
            if (isShowing() && !foregroundPackage.equals(targetPackage)) {
                Log.i(TAG, "dismissed after foreground changed to " + foregroundPackage);
                dismissOnMain(dialog, "foreground change", SystemClock.uptimeMillis(), true);
            }
        });
    }

    /** Everything the sheet shows about one app, rebuilt from the stores. */
    private static final class Sheet {
        final View root;
        final TextView scope;
        final TextView note;
        final Button modesTab;
        final Button colorTab;
        final Button refreshTab;
        final View modePanel;
        final View colorPanel;
        final View refreshPanel;
        final ModeCards modes;
        final ColorSteppers colors;
        final RefreshControls refresh;
        final SegmentedControl refreshScope;
        int tab = TAB_MODES;

        Sheet(View root, ModeCards modes, ColorSteppers colors, RefreshControls refresh) {
            this.root = root;
            this.modes = modes;
            this.colors = colors;
            this.refresh = refresh;
            scope = root.findViewById(R.id.quick_scope);
            note = root.findViewById(R.id.quick_note);
            modesTab = root.findViewById(R.id.quick_tab_modes);
            colorTab = root.findViewById(R.id.quick_tab_color);
            refreshTab = root.findViewById(R.id.quick_tab_refresh);
            modePanel = root.findViewById(R.id.quick_mode_choices);
            colorPanel = root.findViewById(R.id.quick_color_panel);
            refreshPanel = root.findViewById(R.id.quick_refresh_panel);
            refreshScope = root.findViewById(R.id.refresh_scope);
        }
    }

    private static void showOnMain(Context applicationContext, long requestedAtMs) {
        if (isShowing()) return;
        // Do not schedule a panel clean for a window Android cannot attach.
        // This signature permission is explicit even on legacy shared-UID
        // installations; no user app-op or blanket system UID is required.
        if (applicationContext.checkSelfPermission(
                android.Manifest.permission.SYSTEM_APPLICATION_OVERLAY)
                != PackageManager.PERMISSION_GRANTED) {
            Log.e(TAG, "system application overlay permission missing");
            return;
        }
        final PowerManager power = applicationContext.getSystemService(PowerManager.class);
        if (power != null && !power.isInteractive()) return;
        final long buildStartedMs = SystemClock.uptimeMillis();
        final Display display;
        final DisplayManager displays = applicationContext.getSystemService(DisplayManager.class);
        display = displays == null ? null : displays.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) {
            Log.w(TAG, "default display unavailable");
            return;
        }

        final Context windowContext;
        try {
            windowContext = applicationContext.createDisplayContext(display)
                    .createWindowContext(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null);
        } catch (Throwable error) {
            Log.w(TAG, "could not create overlay window context", error);
            return;
        }

        final String target = DisplayModeService.targetPackage();
        final ModeStore store = new ModeStore(applicationContext);
        final ColorProfileStore colorStore = new ColorProfileStore(applicationContext);
        final DisplayProfile effective = target.isEmpty()
                ? store.defaultProfile() : store.profileFor(target);
        final ColorProfile initialColor = target.isEmpty()
                ? colorStore.defaultProfile() : colorStore.profileFor(target);
        final LayoutInflater inflater = LayoutInflater.from(windowContext);
        final View root = inflater.inflate(R.layout.activity_quick_mode, null, false);
        final boolean compact = adaptForAvailableWidth(root);
        ((TextView) root.findViewById(R.id.quick_mode_title)).setText(
                labelFor(windowContext, target));
        final ImageView icon = root.findViewById(R.id.quick_icon);
        final Drawable appIcon = iconFor(windowContext, target);
        if (appIcon != null) icon.setImageDrawable(appIcon);
        else icon.setImageResource(R.drawable.ic_eink_center);

        final Dialog next = new Dialog(windowContext, R.style.Theme_EinkQuickMode);
        final Sheet[] holder = new Sheet[1];
        final ModeCards modes = new ModeCards(root.findViewById(R.id.quick_mode_choices),
                200, 16, compact ? 18f : 21f, compact ? 15f : 16f,
                mode -> select(next, holder[0], store, target, mode));
        modes.setSelected(effective.mode);
        final ColorSteppers colors = new ColorSteppers(root, initialColor, effective.mode,
                profile -> {
                    if (target.isEmpty()) return;
                    colorStore.setProfile(target, profile);
                    DisplayModeService.applyColorSelection(target, profile, true);
                    updateScope(holder[0], store, colorStore, target);
                });
        final RefreshControls refresh = new RefreshControls(root);
        refresh.bind(effective.copy());
        refresh.setListener(profile -> {
            if (target.isEmpty()) return;
            // Any edit makes the refresh group this app's own; the scope
            // segment reflects that rather than gating it.
            store.setAppBehavior(target, profile);
            DisplayModeService.applyAppBehaviorSelection(target, profile);
            holder[0].refreshScope.setValue(1);
            updateScope(holder[0], store, colorStore, target);
            updateNote(holder[0], store, target);
            requestEndpointClean("refresh change", SystemClock.uptimeMillis(),
                    new Rect(activeRegion));
        });
        final Sheet sheet = new Sheet(root, modes, colors, refresh);
        holder[0] = sheet;
        sheet.refreshScope.setOptions(new CharSequence[] {
                windowContext.getString(R.string.default_row),
                windowContext.getString(R.string.scope_this_app)},
                new int[] {0, 1});
        sheet.refreshScope.setValue(store.hasExplicitAppBehavior(target) ? 1 : 0);
        sheet.refreshScope.setOnValueChanged(value -> {
            if (target.isEmpty()) return;
            final DisplayProfile applied;
            if (value == 0) {
                store.clearAppBehavior(target);
                applied = store.profileFor(target);
                refresh.bind(applied.copy());
            } else {
                applied = refresh.value();
                store.setAppBehavior(target, applied);
            }
            DisplayModeService.applyAppBehaviorSelection(target, applied);
            updateScope(sheet, store, colorStore, target);
            updateNote(sheet, store, target);
            requestEndpointClean("refresh scope", SystemClock.uptimeMillis(),
                    new Rect(activeRegion));
        });
        if (target.isEmpty()) {
            modes.setEnabled(false);
            colors.setEnabled(false);
            refresh.setEnabled(false);
            sheet.refreshScope.setEnabled(false);
        }
        updateScope(sheet, store, colorStore, target);
        updateNote(sheet, store, target);

        sheet.modesTab.setOnClickListener(view -> showTab(sheet, store, target, TAB_MODES));
        sheet.colorTab.setOnClickListener(view -> showTab(sheet, store, target, TAB_COLOR));
        sheet.refreshTab.setOnClickListener(view -> showTab(sheet, store, target, TAB_REFRESH));
        root.findViewById(R.id.refresh_help).setOnClickListener(view ->
                showRefreshHelp(next, view));
        styleTabs(sheet, TAB_MODES);

        final Button revert = root.findViewById(R.id.quick_revert);
        revert.setEnabled(!target.isEmpty());
        revert.setOnClickListener(view -> {
            if (target.isEmpty() || dialog != next) return;
            store.clearProfile(target);
            colorStore.setProfile(target, null);
            final DisplayProfile restored = store.profileFor(target);
            final ColorProfile restoredColor = colorStore.profileFor(target);
            modes.setSelected(restored.mode);
            colors.setProfile(restoredColor);
            colors.setMode(restored.mode);
            refresh.bind(restored.copy());
            sheet.refreshScope.setValue(0);
            updateScope(sheet, store, colorStore, target);
            updateNote(sheet, store, target);
            // The preference listeners would reconcile this on the next poll;
            // apply directly so the app behind the sheet changes now.
            DisplayModeService.applyModeSelection(target, restored.mode, applied -> {});
            DisplayModeService.applyColorSelection(target, restoredColor, true);
            DisplayModeService.applyAppBehaviorSelection(target, restored);
            requestEndpointClean("revert", SystemClock.uptimeMillis(), new Rect(activeRegion));
        });
        root.findViewById(R.id.quick_done).setOnClickListener(view ->
                dismissWithRefresh(next, "done", SystemClock.uptimeMillis()));

        next.setContentView(root);
        next.setCancelable(true);
        next.setCanceledOnTouchOutside(true);

        final Window window = next.getWindow();
        if (window == null) {
            Log.w(TAG, "overlay dialog has no window");
            return;
        }
        window.setType(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY);
        window.setBackgroundDrawableResource(android.R.color.transparent);
        window.setWindowAnimations(R.style.Animation_EinkNone);
        window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.addFlags(WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM
                | WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        window.setNavigationBarColor(Color.WHITE);
        window.setDimAmount(0f);
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN);
        final WindowManager.LayoutParams params = window.getAttributes();
        params.width = WindowManager.LayoutParams.MATCH_PARENT;
        params.gravity = Gravity.BOTTOM;
        params.format = PixelFormat.TRANSLUCENT;
        // Zero is only "unspecified" here. Keep a real, empty animation
        // style in the LayoutParams so neither PhoneWindow nor WindowManager
        // can fall back to the Dialog/overlay entrance transition.
        params.windowAnimations = R.style.Animation_EinkNone;
        params.setTitle("E-Ink screen mode");
        params.setSystemApplicationOverlay(true);
        final int windowHeight = lockInitialWindowGeometry(windowContext, root);
        final Rect sheetRegion = bottomRegion(windowContext, windowHeight);
        params.height = windowHeight;
        window.setAttributes(params);

        // Dialog.show() attaches this decor immediately. Materialize and
        // normalize it first, so the first submitted buffer already has the
        // sheet's final geometry and transform. Mutating layout/background
        // after show produced a second traversal which looked like a short
        // bottom-sheet animation on the slow panel.
        final View decor = window.getDecorView();
        decor.setBackgroundColor(Color.TRANSPARENT);
        // TYPE_APPLICATION_OVERLAY still owns the navigation bar while it is
        // focused. Clear LOW_PROFILE inherited from an app and state the icon
        // appearance explicitly: a white bar with black, fully opaque keys.
        decor.setSystemUiVisibility((decor.getSystemUiVisibility()
                & ~View.SYSTEM_UI_FLAG_LOW_PROFILE)
                | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        final WindowInsetsController insetsController = window.getInsetsController();
        if (insetsController != null) {
            insetsController.setSystemBarsAppearance(
                    WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS,
                    WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS);
        }
        snapToFinalState(decor);
        snapToFinalState(root);

        targetPackage = target;
        selectionInFlight = false;
        dismissReason = "close";
        dismissRequestedAtMs = SystemClock.uptimeMillis();
        cleanAfterDismiss = true;
        activeRegion.set(sheetRegion);
        dialog = next;
        next.setOnCancelListener(ignored -> {
            if (dialog == next) {
                dismissReason = "cancel";
                dismissRequestedAtMs = SystemClock.uptimeMillis();
                requestEndpointClean(
                        dismissReason, dismissRequestedAtMs, visibleRegion());
                cleanAfterDismiss = false;
            }
        });
        next.setOnDismissListener(ignored -> {
            if (dialog == next) {
                final String reason = dismissReason;
                final long dismissedAtMs = dismissRequestedAtMs;
                final boolean requestClean = cleanAfterDismiss;
                final Rect dismissedRegion = visibleRegion();
                dismissRefreshHelpSilently();
                dialog = null;
                targetPackage = "";
                selectionInFlight = false;
                dismissReason = "close";
                dismissRequestedAtMs = 0;
                cleanAfterDismiss = true;
                activeRegion.setEmpty();
                if (requestClean)
                    requestEndpointClean(reason, dismissedAtMs, dismissedRegion);
            }
        });
        // Signal before attaching the window. Any Color #6 full-scene update
        // caused by the final overlay frame can then satisfy this request,
        // instead of first cleaning an intermediate attach and later flashing
        // the same completed scene again.
        requestEndpointClean("open", requestedAtMs, sheetRegion);
        try {
            next.show();
            final long now = SystemClock.uptimeMillis();
            Log.i(TAG, "window added in " + (now - buildStartedMs)
                    + " ms (request-to-window " + (now - requestedAtMs)
                    + " ms, locked height " + windowHeight + ")");
        } catch (Throwable error) {
            if (dialog == next) dialog = null;
            targetPackage = "";
            selectionInFlight = false;
            activeRegion.setEmpty();
            Log.w(TAG, "could not add quick-mode overlay", error);
        }
    }

    private static void styleTabs(Sheet sheet, int tab) {
        final Button[] tabs = {sheet.modesTab, sheet.colorTab, sheet.refreshTab};
        for (int index = 0; index < tabs.length; ++index) {
            final boolean active = index == tab;
            tabs[index].setActivated(active);
            tabs[index].setTypeface(active ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            tabs[index].jumpDrawablesToCurrentState();
        }
    }

    /** A second task-less window: reading help must not change the foreground
     * app, its refresh profile, or the quick sheet's scroll position. Its
     * lifetime is strictly contained in that of the owning quick sheet. */
    private static void showRefreshHelp(Dialog owner, View opener) {
        if (owner != dialog || !owner.isShowing() || refreshHelp != null) return;
        final Context context = owner.getContext();
        final PowerManager power = context.getSystemService(PowerManager.class);
        if (power == null || !power.isInteractive()) return;
        final Dialog next = new Dialog(context, R.style.Theme_EinkGuide) {
            @Override public void dismiss() {
                final boolean current = refreshHelp == this;
                if (current && isShowing() && dialog == owner && owner.isShowing()) {
                    // Signal before detaching, just like the parent overlay.
                    requestEndpointClean("refresh help close", SystemClock.uptimeMillis(),
                            new Rect(refreshHelpRegion));
                }
                try {
                    super.dismiss();
                } finally {
                    if (current) {
                        refreshHelp = null;
                        refreshHelpRegion.setEmpty();
                        if (dialog == owner && owner.isShowing()) opener.requestFocus();
                    }
                }
            }
        };
        final View root = LayoutInflater.from(next.getContext())
                .inflate(R.layout.dialog_refresh_help, null, false);
        final LinearLayout items = root.findViewById(R.id.refresh_help_items);
        addRefreshHelp(items, R.string.refresh_scope_label, R.string.refresh_help_scope_body);
        addRefreshHelp(items, R.string.refresh_idle, R.string.refresh_help_idle_body,
                DisplayMode.COLOR.label);
        addRefreshHelp(items, R.string.refresh_taps, R.string.refresh_help_taps_body,
                DisplayMode.COLOR_FULL_GPU_GHOST.label);
        addRefreshHelp(items, R.string.refresh_pages, R.string.refresh_help_pages_body,
                DisplayMode.COLOR_FULL_GPU_GHOST.label);
        addRefreshHelp(items, R.string.refresh_animation, R.string.refresh_help_animation_body,
                DisplayMode.MONO_FAST.label);
        addRefreshHelp(items, R.string.refresh_delay, R.string.refresh_help_delay_body);
        addRefreshHelp(items, R.string.refresh_help_off_title, R.string.refresh_help_off_body);
        addRefreshHelp(items, R.string.refresh_help_unavailable_title,
                R.string.refresh_help_unavailable_body);
        addRefreshHelp(items, R.string.revert_to_default, R.string.refresh_help_revert_body);
        root.findViewById(R.id.refresh_help_close).setOnClickListener(view -> next.dismiss());
        next.setContentView(root);
        next.setCancelable(true);
        next.setCanceledOnTouchOutside(true);
        final Window window = next.getWindow();
        final WindowManager windows = context.getSystemService(WindowManager.class);
        if (window == null || windows == null) return;
        window.setType(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY);
        window.setBackgroundDrawableResource(android.R.color.transparent);
        window.setWindowAnimations(R.style.Animation_EinkNone);
        window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.addFlags(WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        final WindowMetrics metrics = windows.getMaximumWindowMetrics();
        final Rect bounds = metrics.getBounds();
        final Insets insets = metrics.getWindowInsets().getInsetsIgnoringVisibility(
                WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
        final int availableWidth = bounds.width() - insets.left - insets.right;
        final int availableHeight = bounds.height() - insets.top - insets.bottom;
        final int width = Math.max(1, Math.min(dp(root, 640), availableWidth - dp(root, 32)));
        final int height = Math.max(1, Math.min(dp(root, 900), availableHeight - dp(root, 32)));
        root.measure(View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(height, View.MeasureSpec.AT_MOST));
        final int measuredHeight = Math.min(height, root.getMeasuredHeight());
        root.layout(0, 0, width, measuredHeight);
        final WindowManager.LayoutParams params = window.getAttributes();
        params.width = width;
        params.height = measuredHeight;
        params.gravity = Gravity.CENTER;
        params.windowAnimations = R.style.Animation_EinkNone;
        params.setTitle("E-Ink refresh help");
        params.setSystemApplicationOverlay(true);
        window.setAttributes(params);
        snapToFinalState(window.getDecorView());
        final int left = bounds.left + insets.left + (availableWidth - width) / 2;
        final int top = bounds.top + insets.top + (availableHeight - measuredHeight) / 2;
        refreshHelpRegion.set(left, top, left + width, top + measuredHeight);
        root.addOnLayoutChangeListener((view, l, t, r, b, ol, ot, or, ob) -> {
            if (refreshHelp != next || !view.isAttachedToWindow()) return;
            final int[] location = new int[2];
            view.getLocationOnScreen(location);
            refreshHelpRegion.set(location[0], location[1],
                    location[0] + view.getWidth(), location[1] + view.getHeight());
        });
        refreshHelp = next;
        try {
            requestEndpointClean("refresh help open", SystemClock.uptimeMillis(),
                    new Rect(refreshHelpRegion));
            next.show();
        } catch (RuntimeException error) {
            dismissRefreshHelpSilently();
            Log.w(TAG, "could not show refresh help", error);
        }
    }

    private static void addRefreshHelp(LinearLayout items, int title, int body, Object... args) {
        final View row = LayoutInflater.from(items.getContext())
                .inflate(R.layout.item_refresh_help, items, false);
        ((TextView) row.findViewById(R.id.refresh_help_heading)).setText(title);
        ((TextView) row.findViewById(R.id.refresh_help_body)).setText(
                items.getContext().getString(body, args));
        items.addView(row);
    }

    private static Rect visibleRegion() {
        final Rect region = new Rect(activeRegion);
        region.union(refreshHelpRegion);
        return region;
    }

    private static void dismissRefreshHelpSilently() {
        final Dialog previous = refreshHelp;
        // Remove ownership first: parent teardown / sleep already owns the
        // cleanup, and must not cause a second flash or steal input focus.
        refreshHelp = null;
        refreshHelpRegion.setEmpty();
        if (previous != null) previous.dismiss();
    }

    private static void updateScope(Sheet sheet, ModeStore store,
            ColorProfileStore colorStore, String target) {
        final boolean explicit = !target.isEmpty() && (store.hasExplicitProfile(target)
                || colorStore.explicitProfileFor(target) != null);
        sheet.scope.setActivated(explicit);
        sheet.scope.setText(explicit ? R.string.scope_this_app : R.string.scope_follows_default);
        sheet.scope.jumpDrawablesToCurrentState();
    }

    private static void updateNote(Sheet sheet, ModeStore store, String target) {
        switch (sheet.tab) {
            case TAB_COLOR:
                sheet.note.setText(R.string.quick_note_color);
                break;
            case TAB_REFRESH:
                sheet.note.setText(!target.isEmpty() && store.hasExplicitAppBehavior(target)
                        ? R.string.quick_note_refresh_own
                        : R.string.quick_note_refresh_default);
                break;
            default:
                sheet.note.setText(R.string.quick_note_modes);
                break;
        }
    }

    private static void snapToFinalState(View view) {
        view.clearAnimation();
        view.animate().cancel();
        view.setAlpha(1f);
        view.setTranslationX(0f);
        view.setTranslationY(0f);
        view.setScaleX(1f);
        view.setScaleY(1f);
        view.jumpDrawablesToCurrentState();
    }

    /** The Paper Pro has room for the original three-column controls. The
     * Move is only 578 dp wide, so those same rows make fixed 172 dp steppers
     * overlap or clip their labels. Stack only the control-heavy rows on a
     * compact display; geometry and behaviour on the Paper Pro stay intact. */
    private static boolean adaptForAvailableWidth(View root) {
        final int widthDp = root.getResources().getConfiguration().screenWidthDp;
        final boolean compact = widthDp > 0 && widthDp < 700;
        if (!compact) return false;

        final LinearLayout general = root.findViewById(R.id.color_general);
        general.setOrientation(LinearLayout.VERTICAL);
        final GridLayout colorOnly = root.findViewById(R.id.color_only);
        colorOnly.setColumnCount(1);
        stackControlRow(root.findViewById(R.id.color_reset_row));
        // Help and its labelled scope selector stay on one baseline on both
        // tablets. The end-aligned label wraps within the remaining width.
        stackControlRow(root.findViewById(R.id.refresh_cleanup_row));
        stackControlRow(root.findViewById(R.id.refresh_timing_row));
        setTopMargin(root.findViewById(R.id.refresh_cleanup_label), 16);
        setTopMargin(root.findViewById(R.id.refresh_cleanup_row), 8);
        setTopMargin(root.findViewById(R.id.refresh_timing_label), 20);
        setTopMargin(root.findViewById(R.id.refresh_timing_row), 8);
        compactSegment(root.findViewById(R.id.refresh_idle));
        compactSegment(root.findViewById(R.id.refresh_taps));
        compactSegment(root.findViewById(R.id.refresh_pages));
        compactSegment(root.findViewById(R.id.refresh_animation));
        return true;
    }

    private static void stackControlRow(LinearLayout row) {
        row.setOrientation(LinearLayout.VERTICAL);
        final android.view.ViewGroup.LayoutParams outer = row.getLayoutParams();
        if (outer != null) {
            outer.height = android.view.ViewGroup.LayoutParams.WRAP_CONTENT;
            row.setLayoutParams(outer);
        }
        int visibleIndex = 0;
        for (int index = 0; index < row.getChildCount(); ++index) {
            final View child = row.getChildAt(index);
            if (child instanceof Space) {
                child.setVisibility(View.GONE);
                continue;
            }
            final LinearLayout.LayoutParams params =
                    (LinearLayout.LayoutParams) child.getLayoutParams();
            params.width = LinearLayout.LayoutParams.MATCH_PARENT;
            params.weight = 0f;
            params.setMarginStart(0);
            params.setMarginEnd(0);
            params.topMargin = visibleIndex == 0 ? 0 : dp(row, 10);
            child.setLayoutParams(params);
            visibleIndex++;
        }
    }

    private static void compactSegment(View control) {
        final android.view.ViewGroup.LayoutParams raw = control.getLayoutParams();
        if (!(raw instanceof LinearLayout.LayoutParams)) return;
        final LinearLayout.LayoutParams params = (LinearLayout.LayoutParams) raw;
        params.height = dp(control, 48);
        params.topMargin = dp(control, 6);
        control.setLayoutParams(params);
    }

    private static void setTopMargin(View view, int valueDp) {
        final android.view.ViewGroup.LayoutParams raw = view.getLayoutParams();
        if (!(raw instanceof LinearLayout.LayoutParams)) return;
        final LinearLayout.LayoutParams params = (LinearLayout.LayoutParams) raw;
        params.topMargin = dp(view, valueDp);
        view.setLayoutParams(params);
    }

    private static int dp(View view, int value) {
        return Math.round(value * view.getResources().getDisplayMetrics().density);
    }

    /** PhoneWindow otherwise performs one narrow dialog-style measurement and
     * then a second full-width measurement after attachment. On e-ink those
     * two valid buffers look like a bottom-sheet animation even though every
     * animation resource is disabled. Measure the completed hierarchy at its
     * real display width and lock the resulting content-plus-navbar height
     * before WindowManager ever sees the surface. */
    private static int lockInitialWindowGeometry(Context context, View root) {
        int screenWidth = context.getResources().getDisplayMetrics().widthPixels;
        int screenHeight = context.getResources().getDisplayMetrics().heightPixels;
        int navigationInset = 0;
        final WindowManager windows = context.getSystemService(WindowManager.class);
        if (windows != null) {
            final WindowMetrics metrics = windows.getMaximumWindowMetrics();
            screenWidth = metrics.getBounds().width();
            screenHeight = metrics.getBounds().height();
            final Insets navigation = metrics.getWindowInsets().getInsetsIgnoringVisibility(
                    WindowInsets.Type.navigationBars());
            navigationInset = navigation.bottom;
        }
        final int availableContentHeight = Math.max(0, screenHeight - navigationInset);
        root.measure(
                View.MeasureSpec.makeMeasureSpec(screenWidth, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(
                        availableContentHeight, View.MeasureSpec.AT_MOST));
        final int contentHeight = root.getMeasuredHeight();
        root.layout(0, 0, screenWidth, contentHeight);
        return Math.min(screenHeight, contentHeight + navigationInset);
    }

    private static Rect bottomRegion(Context context, int requestedHeight) {
        int screenWidth = context.getResources().getDisplayMetrics().widthPixels;
        int screenHeight = context.getResources().getDisplayMetrics().heightPixels;
        final WindowManager windows = context.getSystemService(WindowManager.class);
        if (windows != null) {
            final WindowMetrics metrics = windows.getMaximumWindowMetrics();
            screenWidth = metrics.getBounds().width();
            screenHeight = metrics.getBounds().height();
        }
        final int height = Math.max(1, Math.min(requestedHeight, screenHeight));
        return new Rect(0, screenHeight - height, screenWidth, screenHeight);
    }

    /** Swaps the panel's content. The window keeps its geometry, so the only
     * panel cost is the band itself: the settled clean below erases what the
     * previous tab left under a colour waveform. */
    private static void showTab(Sheet sheet, ModeStore store, String target, int tab) {
        if (sheet.tab == tab) return;
        sheet.tab = tab;
        final String reason = tab == TAB_COLOR ? "colour tab"
                : tab == TAB_REFRESH ? "refresh tab" : "modes tab";
        requestEndpointClean(reason, SystemClock.uptimeMillis(), new Rect(activeRegion));
        styleTabs(sheet, tab);
        sheet.modePanel.setVisibility(tab == TAB_MODES ? View.VISIBLE : View.GONE);
        sheet.colorPanel.setVisibility(tab == TAB_COLOR ? View.VISIBLE : View.GONE);
        sheet.refreshPanel.setVisibility(tab == TAB_REFRESH ? View.VISIBLE : View.GONE);
        updateNote(sheet, store, target);
        snapToFinalState(sheet.root);
        sheet.root.requestLayout();
    }

    /** A bounded UI waveform cannot erase colour pigment. This asks for a
     * whole-panel clean, but scopes endpoint activity to the overlay band so a
     * clock or status icon cannot keep restarting it. */
    private static void requestEndpointClean(
            String reason, long requestedAtMs, Rect activityRegion) {
        DisplayModeService.refreshOverlayFull(reason, activityRegion);
        Log.i(TAG, reason + " settled full clean requested in "
                + (SystemClock.uptimeMillis() - requestedAtMs) + " ms");
    }

    /** Removing an overlay surface does not itself clean the glass. Every
     * authored path signals the scoped endpoint before removal; OnDismiss is
     * the fail-safe for an unanticipated framework-owned dismissal. */
    private static void dismissWithRefresh(
            Dialog owner, String reason, long requestedAtMs) {
        dismissOnMain(owner, reason, requestedAtMs, true);
    }

    private static void select(Dialog owner, Sheet sheet, ModeStore store,
            String target, DisplayMode mode) {
        if (owner != dialog || selectionInFlight) return;
        final long selectionStartedMs = SystemClock.uptimeMillis();
        selectionInFlight = true;
        if (sheet != null) sheet.modes.setSelected(mode);
        if (target.isEmpty()) {
            dismissWithRefresh(owner, "selection", selectionStartedMs);
            return;
        }

        // SharedPreferences updates its in-memory value synchronously. Apply
        // the same choice directly through the watcher's host thread before
        // removing this surface, so the reveal frame cannot race the normal
        // preference/task reconciliation path.
        store.setMode(target, mode);
        final long applyStartedMs = SystemClock.uptimeMillis();
        DisplayModeService.applyModeSelection(target, mode, applied -> {
            Log.i(TAG, "selection " + mode.wire + " "
                    + (applied ? "applied" : "queued for retry") + " in "
                    + (SystemClock.uptimeMillis() - applyStartedMs) + " ms");
            dismissWithRefresh(owner, "selection", selectionStartedMs);
        });
    }

    private static String labelFor(Context context, String packageName) {
        if (packageName.isEmpty()) return context.getString(R.string.quick_mode_unknown_app);
        try {
            final PackageManager packages = context.getPackageManager();
            final ApplicationInfo info = packages.getApplicationInfo(packageName, 0);
            return packages.getApplicationLabel(info).toString();
        } catch (PackageManager.NameNotFoundException missing) {
            return packageName;
        }
    }

    private static Drawable iconFor(Context context, String packageName) {
        if (packageName.isEmpty()) return null;
        try {
            return context.getPackageManager().getApplicationIcon(packageName);
        } catch (PackageManager.NameNotFoundException missing) {
            return null;
        }
    }

    private static void dismissOnMain(Dialog owner, String reason,
            long requestedAtMs, boolean requestClean) {
        if (owner == null) return;
        try {
            if (owner.isShowing()) {
                if (owner == dialog) {
                    dismissReason = reason;
                    dismissRequestedAtMs = requestedAtMs;
                    if (requestClean) {
                        // Publish the endpoint before WindowManager removes
                        // the surface. The removal frame then advances this
                        // region-scoped request and a Color #6 completion can
                        // satisfy it without a duplicate flash.
                        requestEndpointClean(
                                reason, requestedAtMs, visibleRegion());
                    }
                    cleanAfterDismiss = false;
                    dismissRefreshHelpSilently();
                }
                owner.dismiss();
            }
        } catch (Throwable error) {
            Log.w(TAG, "could not dismiss quick-mode overlay", error);
        }
    }

    private static void runOnMain(Runnable action) {
        if (Looper.myLooper() == Looper.getMainLooper()) action.run();
        else MAIN.post(action);
    }
}
