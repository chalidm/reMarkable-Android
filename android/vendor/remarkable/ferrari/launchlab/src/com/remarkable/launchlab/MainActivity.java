// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.launchlab;

import android.app.Activity;
import android.animation.ValueAnimator;
import android.content.Intent;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.FrameMetrics;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;

/**
 * LaunchLab replays the rendering behaviour of a third-party app launch as
 * isolated, individually-toggleable steps. It deliberately renders nothing
 * that the requested scenario does not ask for - every on-screen change is a
 * measurement stimulus, and every step plus every actually-rendered frame is
 * logged with a wall-clock millisecond timestamp so host-side displayd
 * journal entries (journalctl -o short-unix) can be attributed to exact guest
 * rendering actions.
 *
 * Scenarios (am start -n com.remarkable.launchlab/.MainActivity --es scenario X):
 *   launch          splash -> skeleton -> staggered covers -> done (default)
 *                   --ei splash_ms 1500 --ei skeleton_ms 800 --ei covers 12
 *                   --ei cover_ms 400 --ez spinner true
 *   static          draw one full screen, then do nothing at all
 *   invalidate_same redraw byte-identical content on a timer
 *                   --ei interval_ms 250 --ei count 20
 *   invalidate_small a 100x100 box cycles colours on a timer
 *                   --ei interval_ms 250 --ei count 20
 *   text_toggle     one TextView alternates two strings
 *                   --ei interval_ms 500 --ei count 20
 *   alpha_anim      alpha animation on a card --ei anim_ms 2000
 *   progress        only an indeterminate spinner --ei anim_ms 5000
 *   full_repaint    whole background alternates two near-identical greys
 *                   --ei interval_ms 500 --ei count 10 --ei grey_delta 8
 */
public final class MainActivity extends Activity {
    private static final String TAG = "LaunchLab";

    final Handler handler = new Handler(Looper.getMainLooper());
    private final List<Runnable> pendingSteps = new ArrayList<>();
    private FrameLayout stage;
    private long renderedFrames;
    private Window.OnFrameMetricsAvailableListener frameListener;

    private static void log(String message) {
        Log.i(TAG, "wall=" + System.currentTimeMillis() + " " + message);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        log("lifecycle=onCreate");
        stage = new FrameLayout(this);
        stage.setBackgroundColor(Color.WHITE);
        setContentView(stage);
        frameListener = (window, metrics, dropCount) -> {
            renderedFrames++;
            long totalMs = metrics.getMetric(FrameMetrics.TOTAL_DURATION) / 1_000_000L;
            log("frame n=" + renderedFrames + " total_ms=" + totalMs);
        };
        getWindow().addOnFrameMetricsAvailableListener(frameListener, handler);
        runScenario(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        log("lifecycle=onNewIntent");
        runScenario(intent);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        log("lifecycle=windowFocus focus=" + hasFocus);
    }

    @Override
    protected void onResume() {
        super.onResume();
        log("lifecycle=onResume");
    }

    @Override
    protected void onPause() {
        super.onPause();
        log("lifecycle=onPause");
    }

    @Override
    protected void onDestroy() {
        if (frameListener != null)
            getWindow().removeOnFrameMetricsAvailableListener(frameListener);
        log("lifecycle=onDestroy");
        super.onDestroy();
    }

    private void cancelPending() {
        for (Runnable step : pendingSteps) handler.removeCallbacks(step);
        pendingSteps.clear();
    }

    private void schedule(long delayMs, String name, Runnable action) {
        Runnable step = () -> {
            log("step=" + name + " state=begin");
            action.run();
            log("step=" + name + " state=posted");
        };
        pendingSteps.add(step);
        handler.postDelayed(step, delayMs);
    }

    private void runScenario(Intent intent) {
        cancelPending();
        stage.removeAllViews();
        stage.setBackgroundColor(Color.WHITE);
        String scenario = intent.getStringExtra("scenario");
        if (scenario == null) scenario = "launch";
        int intervalMs = intent.getIntExtra("interval_ms", 250);
        int count = intent.getIntExtra("count", 20);
        log("scenario=" + scenario + " config interval_ms=" + intervalMs +
                " count=" + count + " extras=" + intent.getExtras());
        switch (scenario) {
            case "static": runStatic(); break;
            case "invalidate_same": runInvalidateSame(intervalMs, count); break;
            case "invalidate_small": runInvalidateSmall(intervalMs, count); break;
            case "text_toggle": runTextToggle(intervalMs, count); break;
            case "alpha_anim": runAlphaAnim(intent.getIntExtra("anim_ms", 2000)); break;
            case "progress": runProgress(intent.getIntExtra("anim_ms", 5000)); break;
            case "full_repaint":
                runFullRepaint(intervalMs, intent.getIntExtra("count", 10),
                        intent.getIntExtra("grey_delta", 8));
                break;
            default: runLaunch(intent); break;
        }
    }

    // ------------------------------------------------------------------ launch

    /**
     * Self-driven spinner: the device disables system animator scales, so
     * ProgressBar/ValueAnimator never render here - but real apps ship
     * self-invalidating spinners (Lottie, custom views) that keep producing
     * frames regardless. This reproduces that behaviour with a configurable
     * frame period.
     */
    private static final class SelfSpinnerView extends View {
        private final Paint paint = new Paint();
        private final Handler handler;
        private final int framePeriodMs;
        private float angle;
        private boolean running = true;
        private long frames;

        SelfSpinnerView(MainActivity activity, int framePeriodMs) {
            super(activity);
            this.handler = activity.handler;
            this.framePeriodMs = framePeriodMs;
            paint.setAntiAlias(true);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(10);
            handler.postDelayed(this::tick, framePeriodMs);
        }

        private void tick() {
            if (!running || !isAttachedToWindow()) return;
            angle = (angle + 30f) % 360f;
            frames++;
            if (frames % 8 == 1) log("spinner frames=" + frames);
            invalidate();
            handler.postDelayed(this::tick, framePeriodMs);
        }

        void stopSpinning() { running = false; }

        @Override
        protected void onDraw(Canvas canvas) {
            paint.setColor(0xFFBBBBBB);
            canvas.drawCircle(getWidth() / 2f, getHeight() / 2f, 38, paint);
            paint.setColor(0xFF333333);
            canvas.drawArc(10, 10, getWidth() - 10, getHeight() - 10,
                    angle, 100, false, paint);
        }
    }

    private void runLaunch(Intent intent) {
        int splashMs = intent.getIntExtra("splash_ms", 1500);
        int skeletonMs = intent.getIntExtra("skeleton_ms", 800);
        int covers = intent.getIntExtra("covers", 12);
        int coverMs = intent.getIntExtra("cover_ms", 400);
        int spinMs = intent.getIntExtra("spin_ms", 125);
        boolean spinner = intent.getBooleanExtra("spinner", true);

        // Splash: white, one centered title - the Kindle-style opening frame.
        TextView splash = new TextView(this);
        splash.setText("LaunchLab");
        splash.setTextSize(48);
        splash.setTextColor(Color.BLACK);
        splash.setGravity(Gravity.CENTER);
        stage.addView(splash, matchParent());
        log("step=splash state=posted");

        final List<View> cards = new ArrayList<>();
        schedule(splashMs, "skeleton", () -> {
            stage.removeAllViews();
            View toolbar = new View(this);
            toolbar.setBackgroundColor(0xFF333333);
            FrameLayout.LayoutParams toolbarParams =
                    new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, 120);
            stage.addView(toolbar, toolbarParams);
            cards.clear();
            for (int i = 0; i < covers; i++) {
                View card = new View(this);
                card.setBackgroundColor(0xFFDDDDDD);
                stage.addView(card, cardParams(i));
                cards.add(card);
            }
            if (spinner) {
                SelfSpinnerView bar = new SelfSpinnerView(this, spinMs);
                bar.setTag("spinner");
                FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(96, 96);
                barParams.gravity = Gravity.CENTER;
                stage.addView(bar, barParams);
            }
        });

        int[] palette = {0xFF7A1F1F, 0xFF1F4D7A, 0xFF2E6B2E, 0xFF6B5A1F,
                         0xFF5A1F6B, 0xFF1F6B62, 0xFF444444, 0xFF8A6642};
        for (int i = 0; i < covers; i++) {
            final int index = i;
            schedule(splashMs + skeletonMs + (long) coverMs * (i + 1), "cover_" + i, () -> {
                if (index >= cards.size()) return;
                View card = cards.get(index);
                card.setBackgroundColor(palette[index % palette.length]);
                TextView title = new TextView(this);
                title.setText("Book " + (index + 1));
                title.setTextColor(Color.WHITE);
                title.setTextSize(18);
                title.setGravity(Gravity.CENTER);
                stage.addView(title, cardParams(index));
            });
        }
        schedule(splashMs + skeletonMs + (long) coverMs * (covers + 1), "done", () -> {
            View bar = stage.findViewWithTag("spinner");
            if (bar instanceof SelfSpinnerView) ((SelfSpinnerView) bar).stopSpinning();
            if (bar != null) stage.removeView(bar);
        });
    }

    private FrameLayout.LayoutParams matchParent() {
        return new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT);
    }

    private FrameLayout.LayoutParams cardParams(int index) {
        int columns = 3;
        int cardWidth = 480;
        int cardHeight = 420;
        int gapX = 40, gapY = 40, topOffset = 200;
        FrameLayout.LayoutParams params =
                new FrameLayout.LayoutParams(cardWidth, cardHeight);
        params.leftMargin = gapX + (index % columns) * (cardWidth + gapX);
        params.topMargin = topOffset + (index / columns) * (cardHeight + gapY);
        return params;
    }

    // ------------------------------------------------------------- primitives

    private void runStatic() {
        TextView content = new TextView(this);
        content.setText("static control screen\nnothing should change after this");
        content.setTextSize(32);
        content.setTextColor(Color.BLACK);
        content.setGravity(Gravity.CENTER);
        stage.addView(content, matchParent());
    }

    /** Draws byte-identical output on every pass; isolates composite jitter. */
    private static final class SamePatternView extends View {
        private final Paint paint = new Paint();
        private long drawPasses;

        SamePatternView(MainActivity activity) {
            super(activity);
            paint.setAntiAlias(true);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            drawPasses++;
            canvas.drawColor(Color.WHITE);
            paint.setColor(Color.BLACK);
            paint.setTextSize(40);
            canvas.drawText("identical content, pass-independent", 100, 300, paint);
            paint.setColor(0xFF7A1F1F);
            canvas.drawRect(100, 400, 700, 800, paint);
            paint.setColor(0xFF1F4D7A);
            canvas.drawRect(800, 400, 1400, 800, paint);
            log("draw pass=" + drawPasses);
        }
    }

    private void runInvalidateSame(int intervalMs, int count) {
        SamePatternView view = new SamePatternView(this);
        stage.addView(view, matchParent());
        for (int i = 1; i <= count; i++)
            schedule((long) intervalMs * i, "invalidate_same_" + i, view::invalidate);
    }

    private void runInvalidateSmall(int intervalMs, int count) {
        View box = new View(this);
        box.setBackgroundColor(Color.BLACK);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(100, 100);
        params.gravity = Gravity.CENTER;
        stage.addView(box, params);
        for (int i = 1; i <= count; i++) {
            final int step = i;
            schedule((long) intervalMs * i, "box_" + i,
                    () -> box.setBackgroundColor(step % 2 == 0 ? Color.BLACK : 0xFF888888));
        }
    }

    private void runTextToggle(int intervalMs, int count) {
        TextView text = new TextView(this);
        text.setText("state A");
        text.setTextSize(36);
        text.setTextColor(Color.BLACK);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT);
        params.gravity = Gravity.CENTER;
        stage.addView(text, params);
        for (int i = 1; i <= count; i++) {
            final int step = i;
            schedule((long) intervalMs * i, "text_" + i,
                    () -> text.setText(step % 2 == 0 ? "state A" : "state B"));
        }
    }

    private void runAlphaAnim(int animMs) {
        View card = new View(this);
        card.setBackgroundColor(0xFF2E6B2E);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(600, 600);
        params.gravity = Gravity.CENTER;
        stage.addView(card, params);
        int steps = 16;
        for (int i = 1; i <= steps; i++) {
            final float phase = (float) i / steps;
            schedule(500 + (long) animMs * i / steps, "alpha_" + i, () ->
                    card.setAlpha(phase < 0.5f ? 1f - 1.6f * phase : 0.2f + 1.6f * (phase - 0.5f)));
        }
    }

    private void runProgress(int animMs) {
        SelfSpinnerView bar = new SelfSpinnerView(this, 125);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(96, 96);
        params.gravity = Gravity.CENTER;
        stage.addView(bar, params);
        schedule(animMs, "progress_done", () -> {
            bar.stopSpinning();
            stage.removeView(bar);
        });
    }

    private void runFullRepaint(int intervalMs, int count, int greyDelta) {
        int base = 0xF0;
        for (int i = 1; i <= count; i++) {
            final int grey = (i % 2 == 0) ? base : base - greyDelta;
            schedule((long) intervalMs * i, "repaint_" + i,
                    () -> stage.setBackgroundColor(Color.rgb(grey, grey, grey)));
        }
    }
}
