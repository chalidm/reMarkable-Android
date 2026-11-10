// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Dialog;
import android.app.KeyguardManager;
import android.content.Context;
import android.content.pm.PackageManager;
import android.content.res.Resources;
import android.graphics.Insets;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.widget.CheckBox;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.List;

/** Task-less first-session guide owned by the existing E-Ink Center service.
 * Host evidence is read on its worker; all window operations stay on main. */
final class NavigationGuide {
    static final String NOTICE = "android-session";
    private static final String TAG = "EinkNavigationGuide";
    private final Context context;
    private final Handler worker;
    private final Handler main = new Handler(Looper.getMainLooper());
    private volatile boolean stopped;
    private Dialog dialog;
    private String shownSession = "";

    NavigationGuide(Context context, Handler worker) {
        this.context = context.getApplicationContext();
        this.worker = worker;
    }

    // Called by both the directory observer and the existing sleep heartbeat.
    // The latter covers events lost while the guest cgroup was frozen.
    void poll() {
        if (stopped) return;
        final String session = readSession();
        main.post(() -> update(session));
    }

    private String readSession() {
        try (FileInputStream input = new FileInputStream("/dev/remarkable/" + NOTICE)) {
            final byte[] data = new byte[96];
            int count = 0;
            while (count < data.length) {
                int got = input.read(data, count, data.length - count);
                if (got < 0) break;
                count += got;
            }
            if (count == data.length) return "";
            return NavigationGuidePolicy.session(
                    new String(data, 0, count, StandardCharsets.US_ASCII));
        } catch (IOException unavailable) {
            // Old hosts / a missing readiness notice fail closed. Never guess
            // readiness from BOOT_COMPLETED, SCREEN_ON or a timer alone.
            return "";
        }
    }

    private void update(String session) {
        if (stopped) return;
        final PowerManager power = context.getSystemService(PowerManager.class);
        final KeyguardManager keyguard = context.getSystemService(KeyguardManager.class);
        final boolean interactive = power != null && power.isInteractive();
        final boolean locked = keyguard == null || keyguard.isKeyguardLocked();
        if (dialog != null && (!session.equals(shownSession) || !interactive || locked))
            hideOnMain();
        if (dialog != null || QuickModeOverlay.isShowing()) return;
        try {
            if (!NavigationGuidePolicy.shouldShow(
                    Settings.Secure.getInt(context.getContentResolver(),
                            NavigationGuidePolicy.HIDDEN, 0) != 0,
                    Settings.Secure.getString(context.getContentResolver(),
                            NavigationGuidePolicy.LAST_SESSION), session, interactive, locked))
                return;
            show(session);
        } catch (RuntimeException error) {
            hideOnMain();
            Log.w(TAG, "Could not open navigation guide; will retry when ready", error);
        }
    }

    private void show(String session) {
        if (context.checkSelfPermission(android.Manifest.permission.SYSTEM_APPLICATION_OVERLAY)
                != PackageManager.PERMISSION_GRANTED) return;
        final DisplayManager displays = context.getSystemService(DisplayManager.class);
        final Display display = displays == null ? null : displays.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) return;
        final Context windowContext = context.createDisplayContext(display)
                .createWindowContext(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null);
        final List<NavigationGuidePolicy.Button> buttons;
        try {
            final String pkg = "com.android.systemui";
            final Resources resources = context.getPackageManager().getResourcesForApplication(pkg);
            final int id = resources.getIdentifier("config_navBarLayout", "string", pkg);
            buttons = NavigationGuidePolicy.buttons(id == 0 ? "" : resources.getString(id));
        } catch (PackageManager.NameNotFoundException | Resources.NotFoundException missing) {
            Log.w(TAG, "Navigation configuration unavailable; deferring guide");
            return;
        }
        if (buttons.isEmpty()) return;
        final Dialog next = new Dialog(windowContext, R.style.Theme_EinkGuide) {
            @Override public void onBackPressed() { closeByUser(); }
        };
        final View root = LayoutInflater.from(next.getContext())
                .inflate(R.layout.dialog_navigation_guide, null, false);
        final LinearLayout items = root.findViewById(R.id.guide_items);
        for (NavigationGuidePolicy.Button button : buttons) {
            switch (button) {
                case REFRESH:
                    addRow(items, windowContext.getDrawable(R.drawable.ic_nav_eink_refresh),
                            R.string.guide_refresh_title, R.string.guide_refresh_body);
                    break;
                case PEN_REFRESH:
                    addRow(items, windowContext.getDrawable(R.drawable.ic_nav_pen_refresh),
                            R.string.guide_pen_title, R.string.guide_pen_body);
                    break;
                case FAST_INK:
                    addRow(items, windowContext.getDrawable(R.drawable.ic_nav_fast_ink),
                            R.string.guide_ink_title, R.string.guide_ink_body);
                    break;
                case MODE:
                    addRow(items, windowContext.getDrawable(R.drawable.ic_nav_eink_mode),
                            R.string.guide_mode_title, R.string.guide_mode_body);
                    break;
                case MARGIN_NOTES:
                    addMarginNotes(items);
                    break;
            }
        }
        root.findViewById(R.id.guide_close).setOnClickListener(view -> closeByUser());
        next.setContentView(root);
        configureWindow(next, root, windowContext, session);
    }

    private void addMarginNotes(LinearLayout items) {
        // Exactly the resource used by Launcher3, not a second drawing that
        // can drift from the real navbar. An absent optional package has no row.
        try {
            final String pkg = "com.remarkable.marginnotes";
            final Resources resources = context.getPackageManager().getResourcesForApplication(pkg);
            final int icon = resources.getIdentifier("ic_nav_margin_notes", "drawable", pkg);
            if (icon != 0) addRow(items, resources.getDrawable(icon, null),
                    R.string.guide_notes_title, R.string.guide_notes_body);
        } catch (PackageManager.NameNotFoundException | Resources.NotFoundException missing) {
            Log.w(TAG, "Margin Notes icon unavailable");
        }
    }

    private void configureWindow(Dialog next, View root, Context windowContext, String session) {
        next.setCanceledOnTouchOutside(false);
        final Window window = next.getWindow();
        if (window == null) return;
        window.setType(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY);
        window.setBackgroundDrawableResource(android.R.color.transparent);
        window.setWindowAnimations(R.style.Animation_EinkNone);
        window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.addFlags(WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        final WindowMetrics metrics = windowContext.getSystemService(WindowManager.class)
                .getCurrentWindowMetrics();
        final Rect bounds = metrics.getBounds();
        final Insets insets = metrics.getWindowInsets().getInsetsIgnoringVisibility(
                WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
        final float density = windowContext.getResources().getDisplayMetrics().density;
        final int margin = Math.round(16 * density);
        final int width = Math.max(1, Math.min(Math.round(600 * density),
                bounds.width() - insets.left - insets.right - 2 * margin));
        final int height = Math.max(1, bounds.height() - insets.top - insets.bottom - 2 * margin);
        root.measure(View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(height, View.MeasureSpec.AT_MOST));
        final WindowManager.LayoutParams params = window.getAttributes();
        params.width = width;
        params.height = Math.min(height, root.getMeasuredHeight());
        params.gravity = Gravity.CENTER;
        params.windowAnimations = R.style.Animation_EinkNone;
        params.setTitle("E-Ink navigation guide");
        params.setSystemApplicationOverlay(true);
        window.setAttributes(params);
        // Set ownership before attach so even a failed attachment is cleaned.
        dialog = next;
        shownSession = session;
        next.show();
        // Never mark a guide shown before WindowManager successfully attaches.
        if (!Settings.Secure.putString(context.getContentResolver(),
                NavigationGuidePolicy.LAST_SESSION, session)) {
            hideOnMain();
            Log.w(TAG, "Could not persist guide session; will retry");
        } else {
            Log.i(TAG, "Navigation guide shown for Android session");
        }
    }

    private static void addRow(LinearLayout items, Drawable icon, int title, int body) {
        final View row = LayoutInflater.from(items.getContext())
                .inflate(R.layout.item_navigation_guide, items, false);
        ((ImageView) row.findViewById(R.id.guide_icon)).setImageDrawable(icon);
        ((TextView) row.findViewById(R.id.guide_row_title)).setText(title);
        ((TextView) row.findViewById(R.id.guide_row_body)).setText(body);
        items.addView(row);
    }

    private void closeByUser() {
        if (dialog == null) return;
        final CheckBox never = dialog.findViewById(R.id.guide_never);
        boolean saved = false;
        try {
            saved = NavigationGuidePolicy.mayClose(never.isChecked(), () ->
                    Settings.Secure.putInt(context.getContentResolver(),
                            NavigationGuidePolicy.HIDDEN, 1));
        } catch (RuntimeException error) {
            Log.w(TAG, "Could not persist guide dismissal", error);
        }
        if (!saved) {
            dialog.findViewById(R.id.guide_error).setVisibility(View.VISIBLE);
            return;
        }
        hideOnMain();
        worker.post(HostControl::settledFullRefresh);
    }

    void hide() { main.post(this::hideOnMain); }

    void stop() {
        stopped = true;
        hide();
    }

    private void hideOnMain() {
        if (dialog != null) {
            dialog.dismiss();
            dialog = null;
            shownSession = "";
        }
        // Sleep, stock switches and service shutdown never save the checkbox.
    }
}
