// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inkpad;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.database.ContentObserver;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;
import com.remarkable.ink.HostInkAccess;

import java.util.ArrayList;
import java.io.File;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** A sketch surface for testing the pen.
 *
 *  Pages, a handful of colours and a handful of nib widths - and a switch for
 *  the host's low-latency ink path, because being able to turn that off and
 *  on while drawing is the only honest way to see what it is worth.
 */
public class DrawActivity extends Activity implements PadView.StrokeListener {

    private static final String FAST_INK_ACTIVE = "remarkable_fast_ink_active";
    private static final String FAST_INK_PACKAGE = "remarkable_fast_ink_package";

    /** Saturated rather than subtle: this panel's colour gamut is narrow, and
     *  washed-out inks come out indistinguishable from grey. */
    private static final int[] PEN_COLORS = {
        0xFF000000, 0xFF5A5A5A, 0xFFC81E1E, 0xFF1140C8, 0xFF117A2E,
    };
    private static final float[] NIB_WIDTHS_DP = {1.2f, 2.4f, 4.5f, 8.0f};
    private static final int DEFAULT_NIB = 1;

    private final List<View> colourSwatches = new ArrayList<>();
    private final List<View> nibButtons = new ArrayList<>();
    /** Host RPCs block on a socket, so they never touch the main thread. */
    private final ExecutorService inkCalls = Executors.newSingleThreadExecutor();

    private Sketchbook sketchbook;
    private File bookDirectory;
    private PadView pad;
    private TextView pageLabel;
    private TextView statsText;
    private TextView eraserButton;
    private TextView fastButton;

    private int colourIndex;
    private int nibIndex = DEFAULT_NIB;
    private boolean fastInk = true;
    private boolean nativeInk;
    private boolean legacyInk;
    private boolean universalInkObserved;
    private final ContentObserver universalInkObserver =
            new ContentObserver(new Handler(Looper.getMainLooper())) {
                @Override public void onChange(boolean selfChange) {
                    syncUniversalInk();
                }
            };
    private final Object commitLock = new Object();
    private boolean commitDrainScheduled;
    private long pendingCommitSampleNs;
    private long pendingCommitReadyNs;
    private long pendingCommitDurationNs;
    private int pendingCommitSamples;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_draw);
        nativeInk = HostInkAccess.supportsNativeInk(this, getPackageName());
        // The legacy fallback broadcasts to E-Ink Center's STATUS_BAR-guarded
        // receiver. Only the old shared system UID holds that permission; a
        // private UID without the host groups can neither draw natively nor
        // reach the controller, so it must not offer a button that does nothing.
        legacyInk = !nativeInk && checkSelfPermission(android.Manifest.permission.STATUS_BAR)
                == PackageManager.PERMISSION_GRANTED;

        bookDirectory = resolveBookDirectory(getIntent());
        if (bookDirectory == null) {
            Toast.makeText(this, R.string.notebook_unavailable, Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        sketchbook = new Sketchbook();
        sketchbook.load(bookDirectory);

        pad = findViewById(R.id.pad);
        pad.setSketchbook(sketchbook);
        pad.setStrokeListener(this);
        pad.setPenColor(PEN_COLORS[colourIndex]);
        pad.setBaseWidth(pixels(NIB_WIDTHS_DP[nibIndex]));

        pageLabel = findViewById(R.id.page_label);
        statsText = findViewById(R.id.stats_text);
        eraserButton = findViewById(R.id.eraser_button);
        fastButton = findViewById(R.id.fast_button);
        if (!nativeInk && !legacyInk) fastButton.setVisibility(View.GONE);

        buildColourSwatches();
        buildNibButtons();
        // Only now do both rows exist; selecting earlier would leave the nib
        // rings unset because there was nothing yet to ring.
        refreshSelections();

        findViewById(R.id.page_previous).setOnClickListener(view -> {
            sketchbook.previous();
            onPageChanged();
        });
        findViewById(R.id.page_next).setOnClickListener(view -> {
            sketchbook.next();
            onPageChanged();
        });
        findViewById(R.id.page_add).setOnClickListener(view -> {
            sketchbook.addPage();
            onPageChanged();
        });
        findViewById(R.id.undo_button).setOnClickListener(view -> {
            sketchbook.undo();
            pad.rebuildPage();
        });
        findViewById(R.id.clear_button).setOnClickListener(view -> confirmClear());
        eraserButton.setOnClickListener(view -> setErasing(!pad.isEraserSelected()));
        fastButton.setOnClickListener(view -> {
            if (!nativeInk) {
                // Old development data can keep Sketch in AID_SYSTEM after
                // an APK update. Do not weaken the host gate or move drawings:
                // ask the already-authorized foreground controller to toggle
                // its ordinary per-app predictor. It resolves the foreground
                // itself; no caller-supplied identity/bounds reach the host.
                try {
                    final Intent toggle = new Intent(
                            "com.remarkable.eink.center.action.FAST_INK_TOGGLE");
                    toggle.setClassName("com.remarkable.eink.center",
                            "com.remarkable.eink.center.NavButtonReceiver");
                    toggle.addFlags(Intent.FLAG_RECEIVER_FOREGROUND);
                    sendBroadcast(toggle);
                } catch (RuntimeException error) {
                    Toast.makeText(this, R.string.fast_ink_unavailable,
                            Toast.LENGTH_SHORT).show();
                }
                return;
            }
            fastInk = !fastInk;
            fastButton.setActivated(fastInk);
            applyHostInk();
        });
        fastButton.setActivated(fastInk);
        if (legacyInk) syncUniversalInk();

        updatePageLabel();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (pad == null) return;
        if (legacyInk) {
            getContentResolver().registerContentObserver(
                    Settings.Secure.getUriFor(FAST_INK_ACTIVE), false, universalInkObserver);
            getContentResolver().registerContentObserver(
                    Settings.Secure.getUriFor(FAST_INK_PACKAGE), false, universalInkObserver);
            universalInkObserved = true;
            syncUniversalInk();
            return;
        }
        // The pad's on-screen position is only known once it has been laid
        // out, and the host needs it in panel pixels.
        pad.post(this::applyHostInk);
    }

    @Override
    protected void onPause() {
        super.onPause();
        // Leaving the host painting into a rectangle this app no longer owns
        // would put pen marks on whatever replaces it.
        if (nativeInk && pad != null) inkCalls.execute(HostInk::disable);
        if (universalInkObserved) {
            getContentResolver().unregisterContentObserver(universalInkObserver);
            universalInkObserved = false;
        }
        if (sketchbook != null && bookDirectory != null) sketchbook.save(bookDirectory);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        final File requested = resolveBookDirectory(intent);
        if (requested == null) {
            Toast.makeText(this, R.string.notebook_unavailable, Toast.LENGTH_LONG).show();
            return;
        }
        if (requested.equals(bookDirectory)) return;
        sketchbook.save(bookDirectory);
        bookDirectory = requested;
        sketchbook = new Sketchbook();
        sketchbook.load(bookDirectory);
        pad.setSketchbook(sketchbook);
        updatePageLabel();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        inkCalls.shutdown();
    }

    @Override
    public void onStrokeFinished(String toolName, float peakPressure, int samples,
            float samplesPerSecond) {
        statsText.setText(String.format(Locale.US, getString(R.string.stats_stroke),
                toolName, peakPressure, samples, samplesPerSecond));
    }

    @Override
    public void onFrameRendered(long sampleTimeNs, long frameReadyTimeNs,
            long drawDurationNs, int samples) {
        if (!nativeInk || !fastInk || sampleTimeNs <= 0L) return;
        synchronized (commitLock) {
            // Latest wins, as it does in the frame broker. This keeps main
            // thread drawing independent from socket latency and bounds the
            // executor to one outstanding commit-drain task.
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
            HostInk.frameCommit(sample, ready, duration, samples);
        }
    }

    private void buildColourSwatches() {
        final LinearLayout row = findViewById(R.id.colour_row);
        for (int index = 0; index < PEN_COLORS.length; index++) {
            final int selected = index;
            final View swatch = buildRingedButton(dot(PEN_COLORS[index], pixels(20f), true));
            swatch.setOnClickListener(view -> {
                colourIndex = selected;
                pad.setPenColor(PEN_COLORS[selected]);
                setErasing(false);
                refreshSelections();
                applyHostInk();
            });
            colourSwatches.add(swatch);
            row.addView(swatch);
        }
    }

    private void buildNibButtons() {
        final LinearLayout row = findViewById(R.id.nib_row);
        for (int index = 0; index < NIB_WIDTHS_DP.length; index++) {
            final int selected = index;
            // The dot is the nib at its true size, so the choice is read
            // rather than decoded from a label.
            final float diameter = Math.max(pixels(4f), pixels(NIB_WIDTHS_DP[index]) * 2.4f);
            final View button = buildRingedButton(dot(Color.BLACK, diameter, false));
            button.setOnClickListener(view -> {
                nibIndex = selected;
                pad.setBaseWidth(pixels(NIB_WIDTHS_DP[selected]));
                refreshSelections();
                applyHostInk();
            });
            nibButtons.add(button);
            row.addView(button);
        }
    }

    /** A fixed-size holder whose ring shows selection, wrapping a dot. */
    private View buildRingedButton(View content) {
        final FrameLayout holder = new FrameLayout(this);
        final int size = getResources().getDimensionPixelSize(R.dimen.swatch_size);
        final int margin = getResources().getDimensionPixelSize(R.dimen.tool_button_margin);
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(size, size);
        params.setMarginStart(margin);
        params.setMarginEnd(margin);
        holder.setLayoutParams(params);
        holder.setClickable(true);
        holder.setFocusable(true);
        holder.addView(content);
        return holder;
    }

    private View dot(int color, float diameter, boolean outlined) {
        final View view = new View(this);
        final GradientDrawable circle = new GradientDrawable();
        circle.setShape(GradientDrawable.OVAL);
        circle.setColor(color);
        // A ring keeps a white or pale swatch from vanishing into the toolbar.
        if (outlined) circle.setStroke(Math.round(pixels(1.5f)), Color.BLACK);
        view.setBackground(circle);
        final int size = Math.round(diameter);
        final FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(size, size);
        params.gravity = Gravity.CENTER;
        view.setLayoutParams(params);
        return view;
    }

    private void refreshSelections() {
        final boolean erasing = pad.isEraserSelected();
        for (int index = 0; index < colourSwatches.size(); index++) {
            ring(colourSwatches.get(index), !erasing && index == colourIndex);
        }
        for (int index = 0; index < nibButtons.size(); index++) {
            ring(nibButtons.get(index), index == nibIndex);
        }
        eraserButton.setActivated(erasing);
    }

    private void ring(View holder, boolean selected) {
        final GradientDrawable outline = new GradientDrawable();
        outline.setShape(GradientDrawable.OVAL);
        outline.setColor(Color.TRANSPARENT);
        outline.setStroke(Math.round(pixels(3f)), selected ? Color.BLACK : Color.TRANSPARENT);
        holder.setBackground(outline);
    }

    private void setErasing(boolean erasing) {
        pad.setEraserSelected(erasing);
        if (!erasing) pad.setPenColor(PEN_COLORS[colourIndex]);
        refreshSelections();
        applyHostInk();
    }

    private void confirmClear() {
        // Undo only walks back one stroke, so clearing a page is the one
        // action here that can lose real work.
        new AlertDialog.Builder(this)
                .setTitle(R.string.clear_title)
                .setMessage(getString(R.string.clear_message, sketchbook.pageNumber()))
                .setNegativeButton(R.string.clear_cancel, null)
                .setPositiveButton(R.string.clear_confirm, (dialog, which) -> {
                    sketchbook.clearPage();
                    pad.rebuildPage();
                })
                .show();
    }

    private void onPageChanged() {
        updatePageLabel();
        pad.rebuildPage();
    }

    private void updatePageLabel() {
        pageLabel.setText(getString(R.string.inkpad_page_label,
                sketchbook.pageNumber(), sketchbook.pageCount()));
    }

    /** Points the host ink daemon at the drawing area with the current brush,
     *  or takes it out of the picture. */
    private void applyHostInk() {
        if (!nativeInk) {
            syncUniversalInk();
            return;
        }
        if (!fastInk) {
            inkCalls.execute(HostInk::disable);
            return;
        }
        if (pad.getWidth() == 0 || pad.getHeight() == 0) return;
        final Rect bounds = pad.panelBounds();
        final int brush = Math.max(1, Math.round(pad.baseWidth()));
        final int colour = pad.isEraserSelected() ? Color.WHITE : pad.penColor();
        inkCalls.execute(() -> {
            if (HostInk.enable(bounds, colour, brush)) return;
            runOnUiThread(() -> {
                fastInk = false;
                fastButton.setActivated(false);
                Toast.makeText(this, R.string.fast_ink_unavailable, Toast.LENGTH_SHORT).show();
            });
        });
    }

    private void syncUniversalInk() {
        if (!legacyInk || fastButton == null) return;
        final String owner = Settings.Secure.getString(getContentResolver(), FAST_INK_PACKAGE);
        fastInk = getPackageName().equals(owner)
                && Settings.Secure.getInt(getContentResolver(), FAST_INK_ACTIVE, 0) != 0;
        // The controller publishes this only after a host acknowledgement.
        // Opening the app alone must not silently enable or toggle fast ink.
        fastButton.setActivated(fastInk);
        fastButton.setContentDescription(getString(fastInk
                ? R.string.fast_ink_active : R.string.fast_ink_inactive));
    }

    private float pixels(float dp) {
        return TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, dp,
                getResources().getDisplayMetrics());
    }

    /** Only the application hosting this editor owns its notebook files. */
    protected File resolveBookDirectory(Intent intent) {
        return getFilesDir();
    }
}
