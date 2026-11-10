// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.DashPathEffect;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.drawable.ColorDrawable;
import android.util.AttributeSet;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.widget.SeekBar;

/**
 * The one slider used everywhere in E-Ink Center: a row of 12 x 28 dp cells
 * that fill up to the value in a compact segmented level bar. Cells never
 * stretch: a wider bar holds more of them, and the space left after the last
 * whole cell becomes end padding so SeekBar's touch range still coincides
 * exactly with the cells. It keeps SeekBar's
 * touch model (tap or drag anywhere along the bar) but draws no thumb: the
 * stock thumb was a 40 dp ink disc riding a hollow 14 dp pill, and at either
 * end it bulged past the track and merged with the ink fill into one blob.
 * Here the fill boundary is the indicator, and the exact value is always in
 * the label beside the bar. Unavailable draws every cell as a hairline and
 * fills nothing; the cells up to the value keep an ink outline so the saved
 * value stays legible.
 */
public final class EinkSlider extends SeekBar {
    private static final float CELL_WIDTH_DP = 12f;
    private static final float CELL_HEIGHT_DP = 28f;
    private static final float GAP_DP = 4f;

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint outline = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint hairline = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF cell = new RectF();
    private final Paint dash = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF frame = new RectF();
    private CharSequence unavailableReason;
    private final float gap;
    private final float cellWidth;
    private final float cellHeight;
    private final float radius;
    private int cells = 1;

    public EinkSlider(Context context) {
        this(context, null);
    }

    public EinkSlider(Context context, AttributeSet attributes) {
        super(context, attributes);
        final float density = getResources().getDisplayMetrics().density;
        gap = GAP_DP * density;
        cellWidth = CELL_WIDTH_DP * density;
        cellHeight = CELL_HEIGHT_DP * density;
        radius = 2f * density;
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(0xff000000);
        outline.setStyle(Paint.Style.STROKE);
        outline.setStrokeWidth(1.5f * density);
        outline.setColor(0xff000000);
        hairline.setStyle(Paint.Style.STROKE);
        hairline.setStrokeWidth(1f * density);
        hairline.setColor(0xff999999);
        dash.setStyle(Paint.Style.STROKE);
        dash.setStrokeWidth(1.5f * density);
        dash.setColor(0xff000000);
        dash.setPathEffect(new DashPathEffect(new float[] {6f * density, 4f * density}, 0f));
        text.setColor(0xff000000);
        text.setTextSize(14f * getResources().getDisplayMetrics().scaledDensity);
        text.setTextAlign(Paint.Align.CENTER);
        setThumb(null);
        setProgressDrawable(new ColorDrawable(0x00000000));
        setSplitTrack(false);
        setBackground(null);
        setPadding(0, 0, 0, 0);
    }

    @Override public void setEnabled(boolean enabled) {
        super.setEnabled(enabled);
        invalidate();
    }

    /** Replace the bar with a dashed box carrying the reason; null offers the
     * bar again. Touch is swallowed while unavailable. */
    void setUnavailable(CharSequence reason) {
        unavailableReason = reason;
        invalidate();
    }

    /** As many whole cells as fit; the remainder is end padding, which is
     * also what keeps AbsSeekBar's touch-to-value mapping on the cells. */
    @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        cells = Math.max(1, (int) Math.floor((width + gap) / (cellWidth + gap)));
        final int used = Math.round(cells * cellWidth + (cells - 1) * gap);
        final int remainder = Math.max(0, width - used);
        if (getPaddingLeft() != 0 || getPaddingRight() != remainder
                || getPaddingTop() != 0 || getPaddingBottom() != 0) {
            setPadding(0, 0, remainder, 0);
        }
    }

    // AbsSeekBar only invalidates through its thumb; with none, a programmatic
    // setProgress, a drag or an arrow key would change the value and the
    // label while the bar kept its old fill. Repaint on every path ourselves.
    @Override public synchronized void setProgress(int progress) {
        super.setProgress(progress);
        invalidate();
    }

    @Override public void setProgress(int progress, boolean animate) {
        super.setProgress(progress, false);
        invalidate();
    }

    @Override public boolean onTouchEvent(MotionEvent event) {
        if (unavailableReason != null) return true;
        final boolean handled = super.onTouchEvent(event);
        invalidate();
        return handled;
    }

    @Override public boolean onKeyDown(int keyCode, KeyEvent event) {
        final boolean handled = super.onKeyDown(keyCode, event);
        invalidate();
        return handled;
    }

    @Override protected synchronized void onDraw(Canvas canvas) {
        if (getWidth() <= 0) return;
        if (unavailableReason != null) {
            final float inset = dash.getStrokeWidth() / 2f;
            frame.set(inset, inset, getWidth() - getPaddingRight() - inset,
                    getHeight() - inset);
            canvas.drawRoundRect(frame, radius * 2f, radius * 2f, dash);
            final float baseline = frame.centerY() - (text.descent() + text.ascent()) / 2f;
            canvas.drawText(unavailableReason.toString(), frame.centerX(), baseline, text);
            return;
        }
        final float top = (getHeight() - cellHeight) / 2f;
        final int range = Math.max(1, getMax() - getMin());
        final int filled = Math.round((getProgress() - getMin()) * (float) cells / range);
        final boolean enabled = isEnabled();
        for (int index = 0; index < cells; ++index) {
            final float x = index * (cellWidth + gap);
            cell.set(x, top, x + cellWidth, top + cellHeight);
            if (enabled && index < filled) {
                canvas.drawRoundRect(cell, radius, radius, fill);
                continue;
            }
            final Paint stroke = enabled || index < filled ? outline : hairline;
            final float inset = stroke.getStrokeWidth() / 2f;
            cell.inset(inset, inset);
            canvas.drawRoundRect(cell, radius, radius, stroke);
        }
    }
}
