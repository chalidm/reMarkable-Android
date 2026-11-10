// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inklauncher;

import android.app.Activity;
import android.app.StatusBarManager;
import android.content.ClipData;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.os.BatteryManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.text.format.DateFormat;
import android.util.Log;
import android.view.DragEvent;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.TextView;
import androidx.recyclerview.widget.GridLayoutManager;
import androidx.recyclerview.widget.RecyclerView;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class HomeActivity extends Activity implements AppGridAdapter.Listener {
    private static final String TAG = "InkLauncher";
    private static final String CALENDAR_PACKAGE = "com.android.calendar";
    private static final String CLOCK_PACKAGE = "com.android.deskclock";
    // Written by E-Ink Center. Secure settings provide one device-local
    // contract between these separately sandboxed privileged apps.
    private static final String CLOCK_COMPONENT_SETTING =
            "remarkable_home_clock_component";
    private static final String CALENDAR_COMPONENT_SETTING =
            "remarkable_home_calendar_component";
    private static final int COLUMNS = 4;
    private static final long FULL_REFRESH_SETTLE_MS = 1200;
    private static final long DRAG_EDGE_DWELL_MS = 300;
    private static final ComponentName HOME_SETTLED_RECEIVER = new ComponentName(
            "com.android.launcher3",
            "com.android.launcher3.taskbar.NavbarButtonsViewController$HomeSettledReceiver");

    private final List<AppEntry> apps = new ArrayList<>();
    private final List<List<AppEntry>> pages = new ArrayList<>();
    private AppOrderStore order;
    private AppGridAdapter adapter;
    private View homeRoot;
    private RecyclerView grid;
    private GridLayoutManager layout;
    private TextView rearrangeDone;
    private boolean rearranging;
    private TextView clock;
    private TextView date;
    private TextView battery;
    private TextView pagerPrevious;
    private TextView pagerNext;
    private TextView pagerPosition;
    /** Index of the stable default Home page inside {@link #pages}. */
    private int homePage;
    private int page;
    /** How far a fling must travel before it counts as a page turn. */
    private static final int SWIPE_MIN_DISTANCE_PX = 160;
    /** A pull this far straight down opens the notification shade. The 36dp
     *  status bar is a small target on this panel; the home surface has no
     *  vertical gesture of its own outside rearranging, so it forwards one. */
    private int shadePullDistancePx;
    private int dragEdgeWidthPx;
    private float shadePullDownX;
    private float shadePullDownY;
    private boolean shadePullArmed;
    private int cellsPerPage;
    private AppEntry draggedApp;
    private int dragOriginPage;
    private int dragOriginPosition;
    private int pendingDragPageDirection;
    private boolean dragEdgeLatched;
    private boolean dragDropCommitted;
    private final ExecutorService appLoader = Executors.newSingleThreadExecutor();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Map<ComponentName, Drawable> iconCache = new ConcurrentHashMap<>();
    private int loadGeneration;
    private boolean started;
    private boolean homeResumed;
    private boolean contentLoading;
    private boolean refreshCompletedForResume;
    // A repeated HOME intent briefly pauses/resumes this singleTask Activity
    // without actually hiding its window. Only a real stop means another task
    // could have changed the glass and therefore earns a new settled clean.
    private boolean stoppedSinceRefresh = true;

    private final Runnable dragPageTurn = () -> {
        final int direction = pendingDragPageDirection;
        pendingDragPageDirection = 0;
        if (draggedApp == null || direction == 0) return;
        showAdjacentDragPage(direction);
        // Do not create a stream of empty pages while the pointer is parked at
        // an edge. Moving back into the page re-arms the next edge crossing.
        dragEdgeLatched = true;
    };

    private final Runnable settledFullRefresh = () -> {
        if (!started || !homeResumed || !hasWindowFocus()
                || contentLoading || rearranging || refreshCompletedForResume) {
            return;
        }
        refreshCompletedForResume = true;
        final Intent settled = new Intent(
                "com.remarkable.inklauncher.action.HOME_SETTLED")
                .setComponent(HOME_SETTLED_RECEIVER)
                .addFlags(Intent.FLAG_RECEIVER_FOREGROUND);
        sendBroadcast(settled);
        Log.i(TAG, "home settled; requested one full refresh");
    };

    private final BroadcastReceiver clockReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            updateClock();
        }
    };

    private final BroadcastReceiver batteryReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            updateBattery(intent);
        }
    };

    private final BroadcastReceiver packageReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            final Uri data = intent.getData();
            final String changedPackage = data == null ? null : data.getSchemeSpecificPart();
            if (changedPackage != null) {
                iconCache.keySet().removeIf(
                        component -> changedPackage.equals(component.getPackageName()));
            }
            loadApps();
        }
    };

    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                shadePullDownX = event.getRawX();
                shadePullDownY = event.getRawY();
                shadePullArmed = !rearranging;
                break;
            case MotionEvent.ACTION_MOVE:
                if (shadePullArmed && !rearranging) {
                    final float dx = event.getRawX() - shadePullDownX;
                    final float dy = event.getRawY() - shadePullDownY;
                    if (dy > shadePullDistancePx && dy > 2f * Math.abs(dx)) {
                        // Fire without consuming the gesture: the shade window
                        // takes over the screen, and nothing under this pull
                        // reacts to a vertical drag anyway.
                        shadePullArmed = false;
                        openNotificationShade();
                    }
                } else if (rearranging) {
                    shadePullArmed = false;
                }
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                shadePullArmed = false;
                break;
        }
        return super.dispatchTouchEvent(event);
    }

    private void openNotificationShade() {
        final StatusBarManager statusBar = getSystemService(StatusBarManager.class);
        if (statusBar == null) {
            return;
        }
        try {
            statusBar.expandNotificationsPanel();
        } catch (RuntimeException rejected) {
            Log.w(TAG, "could not open the notification shade", rejected);
        }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_home);
        shadePullDistancePx = ViewConfiguration.get(this).getScaledTouchSlop() * 4;
        dragEdgeWidthPx = getResources().getDimensionPixelSize(R.dimen.page_drag_edge_width);
        homeRoot = findViewById(R.id.home_root);
        clock = findViewById(R.id.clock);
        clock.setOnClickListener(view -> launchClock());
        date = findViewById(R.id.date);
        date.setOnClickListener(view -> launchCalendar());
        battery = findViewById(R.id.battery);
        grid = findViewById(R.id.grid);
        pagerPrevious = findViewById(R.id.pager_previous);
        pagerNext = findViewById(R.id.pager_next);
        pagerPosition = findViewById(R.id.pager_position);

        rearrangeDone = findViewById(R.id.rearrange_done);
        order = new AppOrderStore(this);

        adapter = new AppGridAdapter(this, this);
        // Every page is a fixed grid. Page changes replace it atomically so the
        // panel never has to render a horizontally animated transition.
        layout = new GridLayoutManager(this, COLUMNS) {
            @Override public boolean canScrollVertically() { return false; }
        };
        grid.setLayoutManager(layout);
        grid.setAdapter(adapter);
        grid.setHasFixedSize(true);
        grid.setItemAnimator(null); // motion-free by design
        // Listen on the full-width Home surface. The icon grid is inset, and a
        // listener on the grid loses the drag at the physical screen edge.
        homeRoot.setOnDragListener(this::onHomeDrag);

        pagerPrevious.setOnClickListener(view -> showPage(page - 1));
        pagerNext.setOnClickListener(view -> showPage(page + 1));

        // A horizontal swipe turns the page, which is what the gesture means
        // everywhere else on a paged home screen. The buttons stay: a swipe
        // leaves no trace of itself, and on a panel that does not animate the
        // page turn there is nothing to suggest the gesture exists.
        final GestureDetector pageSwipe = new GestureDetector(this,
                new GestureDetector.SimpleOnGestureListener() {
                    @Override public boolean onFling(MotionEvent down, MotionEvent up,
                                                     float velocityX, float velocityY) {
                        if (draggedApp != null || down == null || up == null) return false;
                        final float dx = up.getX() - down.getX();
                        // Only a decisively horizontal fling: a drag that is
                        // mostly vertical belongs to the list, not the pager.
                        if (Math.abs(dx) < SWIPE_MIN_DISTANCE_PX
                                || Math.abs(dx) < Math.abs(up.getY() - down.getY())) {
                            return false;
                        }
                        showPage(dx < 0 ? page + 1 : page - 1);
                        return true;
                    }
                });
        grid.addOnItemTouchListener(new RecyclerView.SimpleOnItemTouchListener() {
            @Override public boolean onInterceptTouchEvent(RecyclerView view, MotionEvent event) {
                // Only claim the gesture once it is recognised, so taps and
                // long-press drags reach the cells untouched.
                return pageSwipe.onTouchEvent(event);
            }
        });
        rearrangeDone.setOnClickListener(view -> setRearranging(false));

        // Page capacity depends on the measured grid height; pages are whole
        // rows so navigation swaps a full static page, never a partial scroll.
        grid.addOnLayoutChangeListener(
                (view, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom) -> {
                    int height = bottom - top;
                    if (height > 0 && height != oldBottom - oldTop) {
                        computeCapacity(height);
                    }
                });
    }

    @Override protected void onStart() {
        super.onStart();
        started = true;
        IntentFilter clockFilter = new IntentFilter();
        clockFilter.addAction(Intent.ACTION_TIME_TICK);
        clockFilter.addAction(Intent.ACTION_TIME_CHANGED);
        clockFilter.addAction(Intent.ACTION_TIMEZONE_CHANGED);
        clockFilter.addAction(Intent.ACTION_DATE_CHANGED);
        registerReceiver(clockReceiver, clockFilter);
        Intent stickyBattery = registerReceiver(
                batteryReceiver, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (stickyBattery != null) {
            updateBattery(stickyBattery);
        }
        IntentFilter packageFilter = new IntentFilter();
        packageFilter.addAction(Intent.ACTION_PACKAGE_ADDED);
        packageFilter.addAction(Intent.ACTION_PACKAGE_CHANGED);
        packageFilter.addAction(Intent.ACTION_PACKAGE_REMOVED);
        packageFilter.addAction(Intent.ACTION_PACKAGE_REPLACED);
        packageFilter.addDataScheme("package");
        registerReceiver(packageReceiver, packageFilter);

        updateClock();
        loadApps();
    }

    @Override protected void onResume() {
        super.onResume();
        homeResumed = true;
        if (stoppedSinceRefresh) {
            stoppedSinceRefresh = false;
            refreshCompletedForResume = false;
        }
        scheduleSettledFullRefresh();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) scheduleSettledFullRefresh();
        else mainHandler.removeCallbacks(settledFullRefresh);
    }

    @Override protected void onPause() {
        homeResumed = false;
        mainHandler.removeCallbacks(settledFullRefresh);
        super.onPause();
    }

    @Override protected void onStop() {
        started = false;
        stoppedSinceRefresh = true;
        contentLoading = false;
        ++loadGeneration;
        mainHandler.removeCallbacks(settledFullRefresh);
        mainHandler.removeCallbacks(dragPageTurn);
        if (draggedApp != null) {
            if (!dragDropCommitted) restoreDraggedAppToOrigin();
            cleanupEmptySidePages();
            rebuildFlatAppOrder();
            order.savePages(pages, homePage);
            clearDragState();
        }
        unregisterReceiver(clockReceiver);
        unregisterReceiver(batteryReceiver);
        unregisterReceiver(packageReceiver);
        super.onStop();
    }

    @Override protected void onDestroy() {
        mainHandler.removeCallbacks(settledFullRefresh);
        mainHandler.removeCallbacks(dragPageTurn);
        appLoader.shutdownNow();
        super.onDestroy();
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        // Pressing Home again returns to the default page. If that changes no
        // pixels, retain the completed-refresh guard: an idempotent HOME key
        // must not flash a screen which is already clean.
        final boolean pageChanged = page != homePage;
        if (pageChanged) refreshCompletedForResume = false;
        showPage(homePage);
    }

    @Override public void onBackPressed() {
        // Back leaves rearrange mode; otherwise the home screen is the bottom
        // of the navigation stack and does nothing.
        if (rearranging) setRearranging(false);
    }

    // --- Rearranging -------------------------------------------------------

    @Override public void onAppClicked(AppEntry entry) {
        if (rearranging) showAppInfo(entry);
        else launch(entry);
    }

    @Override public void onAppLongPressed(AppEntry entry, View source) {
        if (draggedApp != null || pages.isEmpty()) return;
        setRearranging(true);
        dragOriginPage = page;
        dragOriginPosition = pages.get(page).indexOf(entry);
        if (dragOriginPosition < 0) return;

        draggedApp = entry;
        dragDropCommitted = false;
        dragEdgeLatched = false;
        final ClipData clip = ClipData.newPlainText(
                "launcher component", entry.component.flattenToShortString());
        if (!source.startDragAndDrop(clip, new View.DragShadowBuilder(source), entry, 0)) {
            clearDragState();
            return;
        }

        // The framework owns the drag shadow now. Remove the source from its
        // page so dropping it elsewhere is a move rather than a duplicate.
        pages.get(dragOriginPage).remove(dragOriginPosition);
        showPage(page);
    }

    private void setRearranging(boolean value) {
        if (rearranging == value) return;
        if (!value && draggedApp != null) return;
        rearranging = value;
        adapter.setRearranging(value);
        showPage(page);
    }

    private boolean onHomeDrag(View ignored, DragEvent event) {
        if (!(event.getLocalState() instanceof AppEntry)) return false;
        switch (event.getAction()) {
            case DragEvent.ACTION_DRAG_STARTED:
                return draggedApp == event.getLocalState();
            case DragEvent.ACTION_DRAG_LOCATION:
                updateDragPageTarget(event.getX());
                return true;
            case DragEvent.ACTION_DRAG_EXITED:
                cancelDragPageTurn();
                return true;
            case DragEvent.ACTION_DROP:
                cancelDragPageTurn();
                if (draggedApp == null || pages.isEmpty()) return false;
                final List<AppEntry> destination = pages.get(page);
                destination.add(dropPosition(event.getX(), event.getY(), destination.size()),
                        draggedApp);
                normalizeOverflowFrom(page);
                dragDropCommitted = true;
                showPage(page);
                return true;
            case DragEvent.ACTION_DRAG_ENDED:
                cancelDragPageTurn();
                if (draggedApp == null) return true;
                if (!dragDropCommitted) {
                    restoreDraggedAppToOrigin();
                    page = dragOriginPage;
                }
                finishDrag();
                return true;
            default:
                return true;
        }
    }

    private int dropPosition(float x, float y, int itemCount) {
        final int[] homeLocation = new int[2];
        final int[] gridLocation = new int[2];
        homeRoot.getLocationOnScreen(homeLocation);
        grid.getLocationOnScreen(gridLocation);
        final float gridX = x + homeLocation[0] - gridLocation[0];
        final float gridY = y + homeLocation[1] - gridLocation[1];
        if (gridX <= 0) return 0;
        if (gridX >= grid.getWidth()) return itemCount;
        final View child = grid.findChildViewUnder(gridX, gridY);
        if (child == null) return itemCount;
        final int position = grid.getChildAdapterPosition(child);
        return position == RecyclerView.NO_POSITION
                ? itemCount : Math.max(0, Math.min(position, itemCount));
    }

    private void updateDragPageTarget(float x) {
        final int direction = x <= dragEdgeWidthPx ? -1
                : x >= homeRoot.getWidth() - dragEdgeWidthPx ? 1 : 0;
        if (direction == 0) {
            cancelDragPageTurn();
            dragEdgeLatched = false;
            return;
        }
        if (dragEdgeLatched || pendingDragPageDirection == direction) return;
        cancelDragPageTurn();
        pendingDragPageDirection = direction;
        mainHandler.postDelayed(dragPageTurn, DRAG_EDGE_DWELL_MS);
    }

    private void cancelDragPageTurn() {
        mainHandler.removeCallbacks(dragPageTurn);
        pendingDragPageDirection = 0;
    }

    /** Moves to an existing neighbour, or exposes a new empty edge page. */
    private void showAdjacentDragPage(int direction) {
        if (direction < 0) {
            if (page == 0) {
                pages.add(0, new ArrayList<>());
                ++homePage;
                ++dragOriginPage;
            } else {
                --page;
            }
        } else if (page == pages.size() - 1) {
            pages.add(new ArrayList<>());
            ++page;
        } else {
            ++page;
        }
        showPage(page);
    }

    private void normalizeOverflowFrom(int firstPage) {
        for (int index = Math.max(0, firstPage); index < pages.size(); ++index) {
            final List<AppEntry> current = pages.get(index);
            if (current.size() <= cellsPerPage) continue;
            final List<AppEntry> overflow = new ArrayList<>(
                    current.subList(cellsPerPage, current.size()));
            current.subList(cellsPerPage, current.size()).clear();
            if (index + 1 == pages.size()) pages.add(new ArrayList<>());
            pages.get(index + 1).addAll(0, overflow);
        }
    }

    private void restoreDraggedAppToOrigin() {
        if (draggedApp == null || pages.isEmpty()) return;
        dragOriginPage = Math.max(0, Math.min(dragOriginPage, pages.size() - 1));
        final List<AppEntry> origin = pages.get(dragOriginPage);
        origin.add(Math.min(dragOriginPosition, origin.size()), draggedApp);
    }

    private void finishDrag() {
        cleanupEmptySidePages();
        rebuildFlatAppOrder();
        order.savePages(pages, homePage);
        clearDragState();
        showPage(page);
    }

    private void clearDragState() {
        draggedApp = null;
        dragOriginPage = 0;
        dragOriginPosition = 0;
        dragDropCommitted = false;
        dragEdgeLatched = false;
        cancelDragPageTurn();
    }

    private void cleanupEmptySidePages() {
        for (int index = pages.size() - 1; index >= 0; --index) {
            if (index == homePage || !pages.get(index).isEmpty()) continue;
            pages.remove(index);
            if (index < homePage) --homePage;
            if (index < page) --page;
            else if (index == page) page = Math.min(page, pages.size() - 1);
        }
        page = Math.max(0, Math.min(page, pages.size() - 1));
    }

    private void rebuildFlatAppOrder() {
        apps.clear();
        for (List<AppEntry> launcherPage : pages) apps.addAll(launcherPage);
    }

    private void computeCapacity(int gridHeight) {
        int rowHeight = getResources().getDimensionPixelSize(R.dimen.cell_height)
                + getResources().getDimensionPixelSize(R.dimen.grid_row_spacing);
        int rows = Math.max(1, gridHeight / rowHeight);
        final int capacity = rows * COLUMNS;
        if (capacity == cellsPerPage) return;
        cellsPerPage = capacity;
        if (!apps.isEmpty() && draggedApp == null) restorePages();
    }

    private void loadApps() {
        final int generation = ++loadGeneration;
        contentLoading = true;
        mainHandler.removeCallbacks(settledFullRefresh);
        final PackageManager packageManager = getPackageManager();
        appLoader.execute(() -> {
            final Intent main = new Intent(Intent.ACTION_MAIN)
                    .addCategory(Intent.CATEGORY_LAUNCHER)
                    // The strict background-app budget intentionally
                    // force-stops disposable apps. A stopped process is not
                    // an uninstalled app and must remain launchable from Home.
                    .addFlags(Intent.FLAG_INCLUDE_STOPPED_PACKAGES);
            final List<ResolveInfo> resolved = packageManager.queryIntentActivities(main, 0);
            final List<AppEntry> loaded = new ArrayList<>(resolved.size());
            for (ResolveInfo info : resolved) {
                if (getPackageName().equals(info.activityInfo.packageName)) continue;
                final ComponentName component = new ComponentName(
                        info.activityInfo.packageName, info.activityInfo.name);
                Drawable icon = iconCache.get(component);
                if (icon == null) {
                    icon = info.loadIcon(packageManager);
                    if (icon != null) iconCache.put(component, icon);
                }
                // PackageManager queries, labels and icon decoding stay off the
                // UI thread. The old page remains usable until this complete,
                // atomically ordered replacement is ready.
                loaded.add(new AppEntry(info.loadLabel(packageManager), component, icon));
            }
            Collections.sort(loaded,
                    (a, b) -> a.label.toString().compareToIgnoreCase(b.label.toString()));
            mainHandler.post(() -> {
                if (!started || generation != loadGeneration || isDestroyed()) return;
                apps.clear();
                apps.addAll(loaded);
                contentLoading = false;
                if (cellsPerPage > 0) restorePages();
            });
        });
    }

    private void restorePages() {
        final int relativePage = pages.isEmpty() ? 0 : page - homePage;
        final AppOrderStore.PageLayout restored = order.restorePages(apps, cellsPerPage);
        pages.clear();
        pages.addAll(restored.pages);
        homePage = restored.homePage;
        page = Math.max(0, Math.min(homePage + relativePage, pages.size() - 1));
        rebuildFlatAppOrder();
        showPage(page);
    }

    private void showPage(int requested) {
        if (cellsPerPage == 0 || pages.isEmpty()) return;
        final int pageCount = pages.size();
        page = Math.max(0, Math.min(requested, pageCount - 1));
        adapter.show(pages.get(page));
        grid.scrollToPosition(0);
        final boolean paged = pageCount > 1;
        pagerPrevious.setVisibility(page > 0 ? View.VISIBLE : View.INVISIBLE);
        pagerNext.setVisibility(page < pageCount - 1 ? View.VISIBLE : View.INVISIBLE);
        pagerPosition.setVisibility(rearranging
                ? View.GONE : paged ? View.VISIBLE : View.INVISIBLE);
        rearrangeDone.setVisibility(rearranging ? View.VISIBLE : View.GONE);
        pagerPosition.setText(getString(R.string.page_indicator, page + 1, pageCount));
        scheduleSettledFullRefresh();
    }

    private void scheduleSettledFullRefresh() {
        mainHandler.removeCallbacks(settledFullRefresh);
        if (!started || !homeResumed || !hasWindowFocus()
                || contentLoading || rearranging || refreshCompletedForResume) {
            return;
        }
        mainHandler.postDelayed(settledFullRefresh, FULL_REFRESH_SETTLE_MS);
    }

    private void launch(AppEntry entry) {
        Intent intent = Intent.makeMainActivity(entry.component)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
        try {
            startActivity(intent);
        } catch (Exception rejected) {
            // A stale entry (app removed between refreshes); rebuild the grid.
            loadApps();
        }
    }

    /** The date is a stable, much larger Calendar target than its grid cell. */
    private void launchCalendar() {
        launchHomeShortcut(CALENDAR_COMPONENT_SETTING, CALENDAR_PACKAGE, "Calendar");
    }

    /** The large home clock doubles as a reliable shortcut to DeskClock. */
    private void launchClock() {
        launchHomeShortcut(CLOCK_COMPONENT_SETTING, CLOCK_PACKAGE, "Clock");
    }

    private void launchHomeShortcut(String setting, String defaultPackage, String label) {
        final Intent custom = configuredHomeShortcut(setting);
        if (custom != null && startHomeShortcut(custom, label)) return;

        final Intent fallback = getPackageManager().getLaunchIntentForPackage(defaultPackage);
        if (!startHomeShortcut(fallback, label)) {
            Log.w(TAG, label + " launcher is unavailable");
        }
    }

    /** Accept only enabled MAIN/LAUNCHER activities, even if a Secure setting
     * is malformed or was written by an unrelated privileged process. */
    private Intent configuredHomeShortcut(String setting) {
        final String flattened = Settings.Secure.getString(getContentResolver(), setting);
        if (flattened == null || flattened.isEmpty()) return null;
        final ComponentName candidate = ComponentName.unflattenFromString(flattened);
        if (candidate == null) return null;

        final Intent query = new Intent(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER)
                .addFlags(Intent.FLAG_INCLUDE_STOPPED_PACKAGES);
        for (ResolveInfo resolved : getPackageManager().queryIntentActivities(query, 0)) {
            if (resolved.activityInfo != null && resolved.activityInfo.enabled
                    && resolved.activityInfo.applicationInfo.enabled
                    && candidate.equals(new ComponentName(
                            resolved.activityInfo.packageName, resolved.activityInfo.name))) {
                return Intent.makeMainActivity(candidate)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                                | Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            }
        }
        return null;
    }

    private boolean startHomeShortcut(Intent intent, String label) {
        if (intent == null) return false;
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                | Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
        try {
            startActivity(intent);
            return true;
        } catch (RuntimeException rejected) {
            Log.w(TAG, "Could not open configured " + label, rejected);
            return false;
        }
    }

    private void showAppInfo(AppEntry entry) {
        Intent intent = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS)
                .setData(Uri.fromParts("package", entry.component.getPackageName(), null))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            startActivity(intent);
        } catch (Exception ignored) {
        }
    }

    private void updateClock() {
        clock.setText(DateFormat.getTimeFormat(this).format(new Date()));
        date.setText(new SimpleDateFormat("EEEE, d MMMM", Locale.getDefault())
                .format(new Date()));
    }

    private void updateBattery(Intent intent) {
        int level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
        int scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, 0);
        int plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        if (level < 0 || scale <= 0) {
            battery.setText("");
            return;
        }
        int percent = Math.round(100f * level / scale);
        battery.setText(plugged != 0 ? percent + " % +" : percent + " %");
    }
}
