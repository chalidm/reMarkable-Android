// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.content.res.ColorStateList;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.remarkable.inkpad.Sketchbook;

import java.io.File;
import java.io.FileOutputStream;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Owns the transparent annotation surface without entering the task stack.
 *
 * Pages are virtual: each one carries a stable id and, once it has been
 * written on, a captured screenshot of the screen it was written over. A page
 * being annotated in this session stays transparent so the pen lands on the
 * live app; turning back to a stored page shows its captured context instead,
 * so a note never loses the content it referred to.
 */
public final class MarginNotesService extends Service implements MarginCanvasView.Listener {
    private static final String TAG = "MarginNotes";
    private static final String CHANNEL = "margin_notes_active";
    private static final int NOTIFICATION_ID = 83;
    private static final long TARGET_WATCH_MS = 750L;
    /** The first watch sample waits out launch transients: the task table can
     *  briefly disagree with the screen while the toggle animation and the
     *  overlay add are still settling. */
    private static final long TARGET_WATCH_GRACE_MS = 2_000L;
    private static final long SAVE_DEBOUNCE_MS = 1_200L;
    private static final int CONTEXT_JPEG_QUALITY = 72;
    /** A small crop of displayd's existing canonical frame is enough to
     *  identify a new app screen without allocating a guest GPU buffer. */
    private static final int SCREEN_PROBE_WIDTH = 162;
    private static final int SCREEN_PROBE_HEIGHT = 192;
    private static final int SCREEN_PIXEL_DELTA = 12;
    private static final double SCREEN_CHANGE_FRACTION = 0.30;
    private static final double SCREEN_STABLE_FRACTION = 0.08;
    private static final long SCREEN_WATCH_MS = 700L;
    private static final long SCREEN_CHANGE_COOLDOWN_MS = 1_400L;
    static final String ACTIVE_SETTING = "remarkable_margin_notes_active";
    private static final String PEN_REFRESH_ACTIVE_SETTING =
            "remarkable_pen_refresh_active";
    static final String PACKAGE_SETTING = "remarkable_margin_notes_package";

    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService inkCalls = Executors.newSingleThreadExecutor();
    /** JPEG compression and context decoding stay off the main thread; the
     *  sketchbook itself is only ever touched on the main thread. */
    private final ExecutorService imageWork = Executors.newSingleThreadExecutor();
    private final ExecutorService screenWork = Executors.newSingleThreadExecutor();
    private final Object commitLock = new Object();

    private WindowManager windows;
    private WindowManager.LayoutParams overlayParams;
    private View overlay;
    private MarginCanvasView canvas;
    private TextView pageLabel;
    private TextView savedLabel;
    private TextView previousButton;
    private TextView nextButton;
    private TextView eraserButton;
    private Sketchbook sketchbook;
    private File bookDirectory;
    private String targetPackage = "";
    private String targetLabel = "";
    /** Pages the user is annotating over the live app in this session; their
     *  canvas background stays transparent. Everything else shows its stored
     *  context image. */
    private final Set<Long> livePages = new HashSet<>();
    /** Captured screen for a live page, held until its first stroke makes it
     *  worth persisting. Keyed by the page it was captured for. */
    private long capturedPageId;
    private Bitmap capturedContext;
    private int capturedCanvasWidth;
    private int capturedCanvasHeight;
    private final Set<Long> persistedContexts = new HashSet<>();
    private int consecutiveTargetMisses;
    // Written by the serialized host-ink executor and sampled by View drawing
    // callbacks on the main thread.
    private volatile boolean predictorEnabled;
    private boolean closing;
    private boolean contextCaptureInProgress;
    private boolean screenProbeInFlight;
    private int screenProbeGeneration;
    private long screenReferencePageId;
    private ScreenFingerprint screenReference;
    private ScreenFingerprint screenCandidate;
    private long lastAutomaticPageAtMs;
    private boolean commitDrainScheduled;
    private long pendingCommitSampleNs;
    private long pendingCommitReadyNs;
    private long pendingCommitDurationNs;
    private int pendingCommitSamples;

    private final Runnable save = this::persistNow;

    private final Runnable targetWatch = new Runnable() {
        @Override public void run() {
            if (overlay == null || closing) return;
            // Mid-stroke the user is demonstrably still here; judging the
            // task table against the screen can wait until the pen lifts.
            if (canvas != null && canvas.isDrawing()) {
                consecutiveTargetMisses = 0;
                main.postDelayed(this, TARGET_WATCH_MS);
                return;
            }
            final String current = NavToggleReceiver.foregroundPackage(
                    MarginNotesService.this);
            if (current != null && !current.equals(targetPackage)) {
                // One stale sample must not tear down a session the user is
                // writing in; the task list lies during transient dialogs and
                // task reordering. Two agreeing samples 750 ms apart mean the
                // user really left the app this book belongs to.
                consecutiveTargetMisses++;
                if (consecutiveTargetMisses >= 2) {
                    Log.i(TAG, "closing after foreground changed from " + targetPackage
                            + " to " + current);
                    closeOverlay();
                    return;
                }
            } else {
                consecutiveTargetMisses = 0;
            }
            main.postDelayed(this, TARGET_WATCH_MS);
        }
    };

    /** Watches the live app, not the physical panel. Captures include this
     *  transparent ink window, but its sparse strokes cannot approach the 30%
     *  threshold; avoiding an alpha toggle keeps the watcher invisible. */
    private final Runnable screenWatch = new Runnable() {
        @Override public void run() {
            if (overlay == null || closing) return;
            if (screenProbeInFlight || contextCaptureInProgress || canvas == null
                    || canvas.isDrawing() || sketchbook == null
                    || !livePages.contains(sketchbook.currentPageId())) {
                main.postDelayed(this, SCREEN_WATCH_MS);
                return;
            }
            final Rect bounds = canvas.panelBounds();
            if (bounds.width() <= 0 || bounds.height() <= 0) {
                main.postDelayed(this, SCREEN_WATCH_MS);
                return;
            }
            final long pageId = sketchbook.currentPageId();
            final int generation = screenProbeGeneration;
            screenProbeInFlight = true;
            screenWork.execute(() -> {
                final ScreenFingerprint fingerprint = captureFingerprint(bounds);
                main.post(() -> {
                    screenProbeInFlight = false;
                    if (generation == screenProbeGeneration && overlay != null && !closing) {
                        observeScreen(pageId, fingerprint);
                    }
                    if (overlay != null && !closing) {
                        main.postDelayed(screenWatch, SCREEN_WATCH_MS);
                    }
                });
            });
        }
    };

    @Override public void onCreate() {
        super.onCreate();
        createNotificationChannel();
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        final String action = intent == null ? null : intent.getAction();
        startForeground(NOTIFICATION_ID, notification(getString(R.string.app_label)));
        if (NavToggleReceiver.ACTION_CLOSE.equals(action)) {
            closeOverlay();
            return START_NOT_STICKY;
        }
        if (!NavToggleReceiver.ACTION_TOGGLE.equals(action)) return START_NOT_STICKY;
        if (overlay != null) {
            closeOverlay();
            return START_NOT_STICKY;
        }
        String requested = intent.getStringExtra(NavToggleReceiver.EXTRA_TARGET);
        if (!NoteStorage.validPackage(requested)) {
            // The toggle sender resolves the target too, but resolve again at
            // the moment the overlay actually opens: this window is what the
            // watchdog will compare against.
            requested = NavToggleReceiver.foregroundPackage(this);
        }
        if (!NoteStorage.validPackage(requested)
                || getPackageName().equals(requested)) {
            Log.w(TAG, "margin notes need a foreground application target");
            stopSelf(startId);
            return START_NOT_STICKY;
        }
        showOverlay(requested);
        return START_NOT_STICKY;
    }

    @Override public IBinder onBind(Intent intent) {
        return null;
    }

    private void showOverlay(String packageName) {
        // This user action selected the write overlay after pen-refresh. The
        // host lease acquisition below clears the authoritative mode; publish
        // the matching navbar state before any overlay pixels appear.
        try {
            Settings.Secure.putInt(getContentResolver(), PEN_REFRESH_ACTIVE_SETTING, 0);
        } catch (Throwable error) {
            Log.w(TAG, "could not clear pen-refresh navbar state", error);
        }
        closing = false;
        targetPackage = packageName;
        targetLabel = labelFor(packageName);
        consecutiveTargetMisses = 0;
        try {
            bookDirectory = NoteStorage.forPackage(this, packageName);
        } catch (RuntimeException error) {
            Log.w(TAG, "could not open app notebook", error);
            stopSelf();
            return;
        }
        sketchbook = new Sketchbook();
        sketchbook.load(bookDirectory);
        livePages.clear();
        persistedContexts.clear();
        dropCapturedContext();
        resetScreenWatch();
        // Opening always lands on a page ready to annotate the screen the
        // user is looking at. Reopening onto a stored page would cover the
        // live app with an old context screenshot; earlier pages stay one
        // page-turn away instead.
        while (sketchbook.hasNext()) sketchbook.next();
        if (!sketchbook.currentPage().isEmpty()) sketchbook.addPage();

        final DisplayManager displayManager = getSystemService(DisplayManager.class);
        final Display display = displayManager == null
                ? null : displayManager.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) {
            Log.w(TAG, "default display unavailable");
            stopSelf();
            return;
        }
        final Context windowContext;
        try {
            windowContext = createDisplayContext(display).createWindowContext(
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY, null);
        } catch (Throwable error) {
            Log.w(TAG, "could not create overlay context", error);
            stopSelf();
            return;
        }
        windows = windowContext.getSystemService(WindowManager.class);
        if (windows == null) {
            stopSelf();
            return;
        }

        final LinearLayout root = new LinearLayout(windowContext);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.TRANSPARENT);
        final LinearLayout toolbar = buildToolbar(windowContext);
        // Match InkPad's 62dp toolbar plus 2dp rule exactly, so opening this
        // vector book there does not shift its saved coordinate system.
        root.addView(toolbar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(62)));
        final View rule = new View(windowContext);
        rule.setBackgroundColor(Color.BLACK);
        root.addView(rule, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(2)));
        canvas = new MarginCanvasView(windowContext);
        canvas.setSketchbook(sketchbook);
        canvas.setListener(this);
        root.addView(canvas, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        overlayParams = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_SPLIT_TOUCH,
                PixelFormat.TRANSLUCENT);
        overlayParams.gravity = Gravity.TOP | Gravity.START;
        overlayParams.setFitInsetsTypes(WindowInsets.Type.systemBars()
                | WindowInsets.Type.displayCutout());
        overlayParams.setTitle("Margin notes: " + packageName);
        try {
            windows.addView(root, overlayParams);
        } catch (Throwable error) {
            Log.w(TAG, "could not add margin-note window", error);
            canvas = null;
            windows = null;
            stopSelf();
            return;
        }
        overlay = root;
        publishState(true);
        startForeground(NOTIFICATION_ID, notification(targetLabel));
        canvas.post(() -> {
            applyPredictor();
            presentCurrentPage();
            resetScreenWatch();
        });
        main.removeCallbacks(targetWatch);
        main.postDelayed(targetWatch, TARGET_WATCH_GRACE_MS);
        Log.i(TAG, "opened " + bookDirectory + " above " + packageName);
    }

    private LinearLayout buildToolbar(Context context) {
        final LinearLayout toolbar = new LinearLayout(context);
        toolbar.setOrientation(LinearLayout.HORIZONTAL);
        toolbar.setGravity(Gravity.CENTER_VERTICAL);
        toolbar.setPadding(dp(12), dp(6), dp(12), dp(6));
        toolbar.setBackgroundColor(Color.WHITE);

        toolbar.addView(button(context, getString(R.string.close), view -> closeOverlay()));
        previousButton = button(context, "‹", view -> {
            if (!sketchbook.hasPrevious()) return;
            persistNow();
            sketchbook.previous();
            pageChanged();
        });
        toolbar.addView(previousButton);
        pageLabel = new TextView(context);
        pageLabel.setTextColor(Color.BLACK);
        pageLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f);
        pageLabel.setGravity(Gravity.CENTER);
        toolbar.addView(pageLabel, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1f));
        nextButton = button(context, "›", view -> {
            if (!sketchbook.hasNext()) return;
            persistNow();
            sketchbook.next();
            pageChanged();
        });
        toolbar.addView(nextButton);
        toolbar.addView(button(context, "+", view -> {
            persistNow();
            sketchbook.addPage();
            pageChanged();
        }));
        toolbar.addView(button(context, getString(R.string.undo), view -> {
            sketchbook.undo();
            canvas.rebuildPage();
            scheduleSave();
        }));
        eraserButton = button(context, getString(R.string.erase), view -> {
            canvas.setErasing(!canvas.isErasing());
            updateEraserButton();
            applyPredictor();
        });
        toolbar.addView(eraserButton);
        savedLabel = new TextView(context);
        savedLabel.setTextColor(0xFF666666);
        savedLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        savedLabel.setGravity(Gravity.CENTER);
        savedLabel.setMinWidth(dp(64));
        toolbar.addView(savedLabel, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        return toolbar;
    }

    private TextView button(Context context, String text, View.OnClickListener listener) {
        final TextView button = new TextView(context);
        button.setText(text);
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f);
        button.setGravity(Gravity.CENTER);
        button.setMinWidth(dp(68));
        button.setPadding(dp(10), 0, dp(10), 0);
        button.setBackground(buttonBackground());
        button.setTextColor(buttonInk());
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT);
        params.setMarginEnd(dp(8));
        button.setLayoutParams(params);
        button.setOnClickListener(listener);
        return button;
    }

    /** Paper buttons: white with an ink border, inverting solid while pressed
     *  so the tap reads instantly on a panel with no ripples or shadows. */
    private StateListDrawable buttonBackground() {
        final StateListDrawable states = new StateListDrawable();
        states.addState(new int[] {android.R.attr.state_pressed}, filledBackground(true));
        states.addState(new int[] {android.R.attr.state_selected}, filledBackground(true));
        states.addState(new int[] {}, filledBackground(false));
        return states;
    }

    private ColorStateList buttonInk() {
        return new ColorStateList(new int[][] {
                {android.R.attr.state_pressed},
                {android.R.attr.state_selected},
                {-android.R.attr.state_enabled},
                {},
        }, new int[] {Color.WHITE, Color.WHITE, 0xFF9A9A9A, Color.BLACK});
    }

    private GradientDrawable filledBackground(boolean selected) {
        final GradientDrawable background = new GradientDrawable();
        background.setColor(selected ? Color.BLACK : Color.WHITE);
        background.setStroke(dp(2), Color.BLACK);
        background.setCornerRadius(0f);
        return background;
    }

    private void updateEraserButton() {
        if (eraserButton == null || canvas == null) return;
        final boolean active = canvas.isErasing();
        eraserButton.setText(active ? R.string.draw : R.string.erase);
        eraserButton.setSelected(active);
    }

    private void pageChanged() {
        canvas.rebuildPage();
        presentCurrentPage();
        resetScreenWatch();
        scheduleSave();
    }

    /** Applies the virtual-page presentation rules for the page now shown and
     *  refreshes the chrome around it. */
    private void presentCurrentPage() {
        if (canvas == null || sketchbook == null) return;
        final long pageId = sketchbook.currentPageId();
        final File stored = NoteStorage.contextFile(bookDirectory, pageId);
        final boolean live = livePages.contains(pageId);
        if (!live && stored.isFile()) {
            // Reviewing a stored page: show the screen it was written over.
            imageWork.execute(() -> {
                final BitmapFactory.Options options = new BitmapFactory.Options();
                options.inPreferredConfig = Bitmap.Config.RGB_565;
                final Bitmap context = BitmapFactory.decodeFile(stored.getPath(), options);
                main.post(() -> {
                    if (canvas != null && sketchbook != null
                            && sketchbook.currentPageId() == pageId) {
                        canvas.setContextBitmap(context);
                    } else if (context != null) {
                        context.recycle();
                    }
                });
            });
        } else {
            // Annotating over the live app. Capture what the user is looking
            // at now, once per page, so the note keeps its context forever.
            canvas.setContextBitmap(null);
            livePages.add(pageId);
            if (!stored.isFile() && !persistedContexts.contains(pageId)
                    && capturedPageId != pageId) {
                captureContextFor(pageId);
            }
        }
        updatePageLabel();
        updatePagerButtons();
    }

    /** Screenshot of the annotation canvas under this overlay. The overlay's own window
     *  is dropped from the capture by taking its layer to zero alpha for the
     *  single captured frame; the panel shows no intermediate state unless a
     *  present happens to race those few milliseconds. */
    private void captureContextFor(long pageId) {
        if (overlay == null || windows == null || overlayParams == null || canvas == null) return;
        final Rect captureBounds = canvas.panelBounds();
        if (captureBounds.width() <= 0 || captureBounds.height() <= 0) return;
        final float restored = overlayParams.alpha;
        contextCaptureInProgress = true;
        try {
            overlayParams.alpha = 0f;
            windows.updateViewLayout(overlay, overlayParams);
        } catch (Throwable error) {
            overlayParams.alpha = restored;
            contextCaptureInProgress = false;
            Log.w(TAG, "could not hide overlay for capture", error);
            return;
        }
        // The relayout that carries alpha to SurfaceFlinger is asynchronous;
        // capturing on the very next main-loop pass can still include this
        // window. Two frame periods of delay is comfortably past the
        // transaction without a visible gap on the panel.
        main.postDelayed(() -> screenWork.execute(() -> {
            final Bitmap shot = CanonicalCaptureClient.capture(
                    captureBounds, captureBounds.width(), captureBounds.height());
            main.post(() -> {
                try {
                    if (overlayParams != null) overlayParams.alpha = restored;
                    if (overlay != null && windows != null && overlayParams != null) {
                        windows.updateViewLayout(overlay, overlayParams);
                    }
                } catch (Throwable error) {
                    Log.w(TAG, "could not restore overlay after capture", error);
                }
                contextCaptureInProgress = false;
                if (shot == null) {
                    Log.w(TAG, "no context captured for page " + pageId);
                    return;
                }
                if (sketchbook == null || sketchbook.currentPageId() != pageId || closing) {
                    shot.recycle();
                    return;
                }
                dropCapturedContext();
                capturedPageId = pageId;
                capturedContext = shot;
                capturedCanvasWidth = captureBounds.width();
                capturedCanvasHeight = captureBounds.height();
            });
        }), 80L);
    }

    private void dropCapturedContext() {
        if (capturedContext != null) capturedContext.recycle();
        capturedContext = null;
        capturedPageId = 0;
        capturedCanvasWidth = 0;
        capturedCanvasHeight = 0;
    }

    private ScreenFingerprint captureFingerprint(Rect bounds) {
        Bitmap software = null;
        try {
            software = CanonicalCaptureClient.capture(
                    bounds, SCREEN_PROBE_WIDTH, SCREEN_PROBE_HEIGHT);
            if (software == null) return null;
            final int[] pixels = new int[software.getWidth() * software.getHeight()];
            software.getPixels(pixels, 0, software.getWidth(), 0, 0,
                    software.getWidth(), software.getHeight());
            return new ScreenFingerprint(software.getWidth(), software.getHeight(), pixels);
        } catch (Throwable error) {
            Log.w(TAG, "screen-change probe failed", error);
            return null;
        } finally {
            if (software != null) software.recycle();
        }
    }

    /** Two samples are required: one establishes the changed candidate and a
     *  second proves the app has settled there. This records the final page,
     *  not a half-scrolled animation frame. */
    private void observeScreen(long pageId, ScreenFingerprint fingerprint) {
        if (fingerprint == null || sketchbook == null || canvas == null
                || sketchbook.currentPageId() != pageId
                || !livePages.contains(pageId)) return;
        if (screenReference == null || screenReferencePageId != pageId) {
            screenReference = fingerprint;
            screenReferencePageId = pageId;
            screenCandidate = null;
            return;
        }
        final double changed = screenReference.changedFraction(fingerprint);
        if (changed < SCREEN_CHANGE_FRACTION) {
            screenCandidate = null;
            return;
        }
        if (screenCandidate == null) {
            screenCandidate = fingerprint;
            return;
        }
        final double stillMoving = screenCandidate.changedFraction(fingerprint);
        if (stillMoving > SCREEN_STABLE_FRACTION) {
            screenCandidate = fingerprint;
            return;
        }
        final long now = SystemClock.uptimeMillis();
        if (now - lastAutomaticPageAtMs < SCREEN_CHANGE_COOLDOWN_MS) return;

        if (sketchbook.currentPage().isEmpty()) {
            // No note refers to the old screen yet. Retarget this staging page
            // rather than manufacturing an empty page for every scroll.
            dropCapturedContext();
            captureContextFor(pageId);
            screenReference = fingerprint;
            screenCandidate = null;
            lastAutomaticPageAtMs = now;
            Log.i(TAG, "screen changed " + Math.round(changed * 100.0)
                    + "%; retargeted empty page " + pageId);
            return;
        }

        persistNow();
        final long previousPage = pageId;
        sketchbook.addPage();
        if (sketchbook.currentPageId() == previousPage) {
            // Sketchbook's runaway-page guard was reached.
            screenReference = fingerprint;
            screenCandidate = null;
            return;
        }
        lastAutomaticPageAtMs = now;
        Log.i(TAG, "screen changed " + Math.round(changed * 100.0)
                + "%; auto-created page " + sketchbook.currentPageId());
        pageChanged();
    }

    private void resetScreenWatch() {
        main.removeCallbacks(screenWatch);
        screenProbeGeneration++;
        screenReferencePageId = 0L;
        screenReference = null;
        screenCandidate = null;
        if (overlay != null && !closing) main.postDelayed(screenWatch, SCREEN_WATCH_MS);
    }

    private static final class ScreenFingerprint {
        final int width;
        final int height;
        final int[] pixels;

        ScreenFingerprint(int width, int height, int[] pixels) {
            this.width = width;
            this.height = height;
            this.pixels = pixels;
        }

        double changedFraction(ScreenFingerprint other) {
            if (other == null || width != other.width || height != other.height
                    || pixels.length != other.pixels.length || pixels.length == 0) return 1.0;
            int changed = 0;
            for (int index = 0; index < pixels.length; index++) {
                final int left = pixels[index];
                final int right = other.pixels[index];
                final int red = Math.abs(((left >>> 16) & 0xFF) - ((right >>> 16) & 0xFF));
                final int green = Math.abs(((left >>> 8) & 0xFF) - ((right >>> 8) & 0xFF));
                final int blue = Math.abs((left & 0xFF) - (right & 0xFF));
                if (Math.max(red, Math.max(green, blue)) >= SCREEN_PIXEL_DELTA) changed++;
            }
            return changed / (double) pixels.length;
        }
    }

    private void updatePageLabel() {
        if (pageLabel == null || sketchbook == null) return;
        pageLabel.setText(getString(R.string.page_label, targetLabel,
                sketchbook.pageNumber(), sketchbook.pageCount()));
    }

    private void updatePagerButtons() {
        if (sketchbook == null) return;
        if (previousButton != null) previousButton.setEnabled(sketchbook.hasPrevious());
        if (nextButton != null) nextButton.setEnabled(sketchbook.hasNext());
    }

    private void applyPredictor() {
        final MarginCanvasView current = canvas;
        if (current == null || current.getWidth() <= 0 || current.getHeight() <= 0) return;
        final boolean enable = !current.isErasing();
        final Rect bounds = current.panelBounds();
        final int width = current.brushWidth();
        inkCalls.execute(() -> {
            if (!enable) {
                if (predictorEnabled) HostInkClient.disable();
                predictorEnabled = false;
                return;
            }
            predictorEnabled = HostInkClient.enable(bounds, width);
            if (!predictorEnabled) Log.w(TAG, "predictive ink unavailable; Android ink remains active");
        });
    }

    @Override public void onStrokeFinished() {
        if (savedLabel != null) savedLabel.setText("");
        scheduleSave();
    }

    @Override public void onFrameRendered(long sampleTimeNs, long frameReadyTimeNs,
            long drawDurationNs, int samples) {
        if (!predictorEnabled || sampleTimeNs <= 0L) return;
        synchronized (commitLock) {
            if (sampleTimeNs >= pendingCommitSampleNs) {
                pendingCommitSampleNs = sampleTimeNs;
                pendingCommitReadyNs = frameReadyTimeNs;
                pendingCommitDurationNs = drawDurationNs;
            }
            pendingCommitSamples = Math.min(Integer.MAX_VALUE,
                    pendingCommitSamples + Math.max(0, samples));
            if (commitDrainScheduled) return;
            commitDrainScheduled = true;
        }
        inkCalls.execute(this::drainFrameCommits);
    }

    private void drainFrameCommits() {
        for (;;) {
            final long sample;
            final long ready;
            final long duration;
            final int samples;
            synchronized (commitLock) {
                sample = pendingCommitSampleNs;
                ready = pendingCommitReadyNs;
                duration = pendingCommitDurationNs;
                samples = pendingCommitSamples;
                pendingCommitSampleNs = 0L;
                pendingCommitReadyNs = 0L;
                pendingCommitDurationNs = 0L;
                pendingCommitSamples = 0;
                if (sample == 0L) {
                    commitDrainScheduled = false;
                    return;
                }
            }
            HostInkClient.frameCommit(sample, ready, duration, samples);
        }
    }

    private void scheduleSave() {
        main.removeCallbacks(save);
        main.postDelayed(save, SAVE_DEBOUNCE_MS);
    }

    /** Persists the book and, when its page has just gained its first
     *  strokes, the captured context that page was written over. Strokes are
     *  serialized on the main thread (the sketchbook is main-thread-owned and
     *  small); the JPEG encode of a captured screen is not, so it is handed
     *  to the image executor with sole ownership of the bitmap. */
    private void persistNow() {
        main.removeCallbacks(save);
        if (sketchbook == null || bookDirectory == null) return;
        final File bookFile = new File(bookDirectory, "sketchbook.bin");
        if (sketchbook.isEmpty() && !bookFile.isFile()) {
            // Nothing was ever written and nothing exists on disk: leaving no
            // file behind beats scattering empty books under every app the
            // toggle was tried on.
            return;
        }
        sketchbook.save(bookDirectory);
        if (!sketchbook.currentPage().isEmpty()) {
            NoteStorage.touchPage(bookDirectory, sketchbook.currentPageId());
        }
        NoteStorage.pruneContexts(bookDirectory, sketchbook.pageIds());
        maybePersistCapturedContext();
        if (savedLabel != null) savedLabel.setText(getString(R.string.saved));
    }

    private void maybePersistCapturedContext() {
        if (capturedContext == null) return;
        final long pageId = capturedPageId;
        if (pageId != sketchbook.currentPageId() || sketchbook.currentPage().isEmpty()) {
            return;
        }
        final Bitmap handedOff = capturedContext;
        final int canvasWidth = capturedCanvasWidth;
        final int canvasHeight = capturedCanvasHeight;
        capturedContext = null;
        capturedPageId = 0;
        capturedCanvasWidth = 0;
        capturedCanvasHeight = 0;
        persistedContexts.add(pageId);
        final File pageDirectory = bookDirectory;
        final File target = NoteStorage.contextFile(pageDirectory, pageId);
        imageWork.execute(() -> {
            final File temporary = new File(target.getPath() + ".tmp");
            try (FileOutputStream output = new FileOutputStream(temporary)) {
                handedOff.compress(Bitmap.CompressFormat.JPEG, CONTEXT_JPEG_QUALITY, output);
                output.getFD().sync();
            } catch (Throwable error) {
                Log.w(TAG, "could not persist page context", error);
                handedOff.recycle();
                temporary.delete();
                return;
            }
            handedOff.recycle();
            if (!temporary.renameTo(target)) {
                Log.w(TAG, "could not place page context " + target);
                temporary.delete();
                return;
            }
            NoteStorage.writeContextInfo(
                    pageDirectory, pageId, canvasWidth, canvasHeight);
        });
    }

    private void closeOverlay() {
        if (closing) return;
        closing = true;
        main.removeCallbacks(targetWatch);
        main.removeCallbacks(screenWatch);
        screenProbeGeneration++;
        screenReference = null;
        screenCandidate = null;
        persistNow();
        dropCapturedContext();
        if (predictorEnabled) inkCalls.execute(HostInkClient::disable);
        predictorEnabled = false;
        if (overlay != null && windows != null) {
            try {
                windows.removeViewImmediate(overlay);
            } catch (Throwable error) {
                Log.w(TAG, "could not remove margin-note window", error);
            }
        }
        if (canvas != null) canvas.setContextBitmap(null);
        overlay = null;
        overlayParams = null;
        canvas = null;
        windows = null;
        publishState(false);
        Log.i(TAG, "closed margin notes for " + targetPackage);
        targetPackage = "";
        targetLabel = "";
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }

    private void publishState(boolean active) {
        try {
            Settings.Secure.putInt(getContentResolver(), ACTIVE_SETTING, active ? 1 : 0);
            Settings.Secure.putString(getContentResolver(), PACKAGE_SETTING,
                    active ? targetPackage : "");
        } catch (Throwable error) {
            Log.w(TAG, "could not publish margin-note state", error);
        }
    }

    private String labelFor(String packageName) {
        try {
            final PackageManager packages = getPackageManager();
            final ApplicationInfo info = packages.getApplicationInfo(packageName, 0);
            return packages.getApplicationLabel(info).toString();
        } catch (PackageManager.NameNotFoundException absent) {
            return packageName;
        }
    }

    private void createNotificationChannel() {
        final NotificationManager notifications = getSystemService(NotificationManager.class);
        if (notifications == null) return;
        final NotificationChannel channel = new NotificationChannel(CHANNEL,
                getString(R.string.notification_channel), NotificationManager.IMPORTANCE_LOW);
        channel.setSound(null, null);
        channel.enableVibration(false);
        notifications.createNotificationChannel(channel);
    }

    private Notification notification(String label) {
        final Intent manager = new Intent(this, MarginNotesActivity.class);
        final PendingIntent content = PendingIntent.getActivity(this, 0, manager,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        final Intent close = new Intent(NavToggleReceiver.ACTION_CLOSE)
                .setClass(this, NavToggleReceiver.class);
        final PendingIntent closeAction = PendingIntent.getBroadcast(this, 1, close,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        return new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_nav_margin_notes_off)
                .setContentTitle(getString(R.string.app_label))
                .setContentText(getString(R.string.notification_active, label))
                .setContentIntent(content)
                .setOngoing(true)
                .addAction(new Notification.Action.Builder(null,
                        getString(R.string.close), closeAction).build())
                .build();
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    @Override public void onDestroy() {
        main.removeCallbacks(targetWatch);
        main.removeCallbacks(screenWatch);
        main.removeCallbacks(save);
        if (overlay != null) closeOverlay();
        else publishState(false);
        inkCalls.shutdown();
        imageWork.shutdown();
        screenWork.shutdown();
        super.onDestroy();
    }
}
