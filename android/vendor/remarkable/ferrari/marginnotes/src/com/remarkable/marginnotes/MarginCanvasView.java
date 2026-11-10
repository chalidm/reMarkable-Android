// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.graphics.Rect;
import android.graphics.RectF;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

import com.remarkable.inkpad.Sketchbook;
import com.remarkable.inkpad.Stroke;

import java.util.List;

/** Transparent vector page rendered above the target app.
 *
 * As in InkPad, geometry is rasterized into sparse software tiles and each
 * pen sample invalidates only its segment. The difference is that untouched
 * and erased pixels remain transparent, exposing the app below.
 */
final class MarginCanvasView extends View {
    interface Listener {
        void onStrokeFinished();
        void onFrameRendered(long sampleTimeNs, long frameReadyTimeNs,
                long drawDurationNs, int samples);
    }

    private static final int INK = Color.BLACK;
    private static final float BASE_WIDTH_DP = 2.4f;

    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint contextPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final PorterDuffXfermode clear = new PorterDuffXfermode(PorterDuff.Mode.CLEAR);
    private final TileCache tiles = new TileCache();
    private final Rect clip = new Rect();
    private final RectF contextBounds = new RectF();
    private final float baseWidth;

    private Sketchbook sketchbook;
    // The page's captured screen context, shown as the page background when
    // reviewing a stored page. Null means the page annotates the live app, so
    // untouched pixels stay transparent.
    private Bitmap context;
    private Listener listener;
    private Stroke active;
    private int activePointer = MotionEvent.INVALID_POINTER_ID;
    private boolean erasing;
    private long latestRasterizedSampleNs;
    private long rasterizedGeneration;
    private long publishedGeneration;
    private int unpublishedSamples;

    MarginCanvasView(Context context) {
        super(context);
        baseWidth = getResources().getDisplayMetrics().density * BASE_WIDTH_DP;
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeJoin(Paint.Join.ROUND);
        setWillNotDraw(false);
        setLayerType(View.LAYER_TYPE_SOFTWARE, null);
    }

    void setSketchbook(Sketchbook value) {
        sketchbook = value;
        rebuildPage();
    }

    void setListener(Listener value) {
        listener = value;
    }

    void setErasing(boolean value) {
        erasing = value;
    }

    void setContextBitmap(Bitmap value) {
        if (context == value) return;
        final Bitmap previous = context;
        context = value;
        if (previous != null) previous.recycle();
        invalidate();
    }

    boolean hasContextBitmap() {
        return context != null;
    }

    /** True while a pen stroke is between its down and lift. */
    boolean isDrawing() {
        return active != null;
    }

    boolean isErasing() {
        return erasing;
    }

    int brushWidth() {
        return Math.max(1, Math.round(baseWidth));
    }

    Rect panelBounds() {
        final int[] origin = new int[2];
        getLocationOnScreen(origin);
        return new Rect(origin[0], origin[1], origin[0] + getWidth(), origin[1] + getHeight());
    }

    void rebuildPage() {
        tiles.resize(getWidth(), getHeight());
        tiles.clear();
        if (sketchbook != null && getWidth() > 0 && getHeight() > 0) {
            for (Stroke stroke : sketchbook.currentPage()) renderStroke(stroke);
        }
        latestRasterizedSampleNs = 0L;
        rasterizedGeneration = 0L;
        publishedGeneration = 0L;
        unpublishedSamples = 0;
        invalidate();
    }

    @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        rebuildPage();
    }

    @Override protected void onDraw(Canvas canvas) {
        final long drawStartedNs = System.nanoTime();
        if (!canvas.getClipBounds(clip)) return;
        if (context != null && getWidth() > 0 && getHeight() > 0) {
            contextBounds.set(0f, 0f, getWidth(), getHeight());
            canvas.drawBitmap(context, null, contextBounds, contextPaint);
        }
        tiles.draw(canvas, clip);
        final long readyNs = System.nanoTime();
        if (listener != null && rasterizedGeneration > publishedGeneration) {
            final long sampleNs = latestRasterizedSampleNs;
            final int samples = unpublishedSamples;
            publishedGeneration = rasterizedGeneration;
            unpublishedSamples = 0;
            listener.onFrameRendered(sampleNs, readyNs, readyNs - drawStartedNs, samples);
        }
    }

    @Override public boolean onTouchEvent(MotionEvent event) {
        if (sketchbook == null) return false;
        final int action = event.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                if (!isPen(event, 0)) return false;
                activePointer = event.getPointerId(0);
                beginStroke(event, 0);
                return true;
            case MotionEvent.ACTION_MOVE: {
                if (active == null) return false;
                final int pointer = event.findPointerIndex(activePointer);
                if (pointer < 0) return false;
                for (int history = 0; history < event.getHistorySize(); history++) {
                    extendStroke(event.getHistoricalX(pointer, history),
                            event.getHistoricalY(pointer, history),
                            widthFor(event.getHistoricalPressure(pointer, history)),
                            event.getHistoricalEventTimeNano(history));
                }
                extendStroke(event.getX(pointer), event.getY(pointer),
                        widthFor(event.getPressure(pointer)), event.getEventTimeNano());
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (active == null) return false;
                final int pointer = event.findPointerIndex(activePointer);
                if (pointer >= 0) {
                    extendStroke(event.getX(pointer), event.getY(pointer),
                            widthFor(event.getPressure(pointer)), event.getEventTimeNano());
                }
                active = null;
                activePointer = MotionEvent.INVALID_POINTER_ID;
                // A whole-view repaint at lift is cheap here and self-heals
                // any region a rotated window buffer failed to carry forward
                // during the per-segment partial invalidations.
                invalidate();
                if (listener != null) listener.onStrokeFinished();
                return true;
            }
            default:
                return false;
        }
    }

    private static boolean isPen(MotionEvent event, int pointer) {
        final int tool = event.getToolType(pointer);
        return tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_ERASER;
    }

    private void beginStroke(MotionEvent event, int pointer) {
        final boolean eraseStroke = erasing
                || event.getToolType(pointer) == MotionEvent.TOOL_TYPE_ERASER;
        active = new Stroke(INK, eraseStroke);
        sketchbook.currentPage().add(active);
        extendStroke(event.getX(pointer), event.getY(pointer),
                widthFor(event.getPressure(pointer)), event.getEventTimeNano());
    }

    private float widthFor(float pressure) {
        if (pressure <= 0f) return baseWidth;
        return baseWidth * Math.max(0.35f, Math.min(1.7f,
                0.45f + 1.05f * Math.min(pressure, 1f)));
    }

    private void extendStroke(float x, float y, float width, long eventTimeNs) {
        if (active == null) return;
        final int previous = active.size() - 1;
        active.add(x, y, width);
        latestRasterizedSampleNs = Math.max(latestRasterizedSampleNs, eventTimeNs);
        rasterizedGeneration++;
        unpublishedSamples++;
        drawSegment(active, previous);

        final float previousWidth = previous < 0 ? width : active.width(previous);
        final float reach = Math.max(width, previousWidth) / 2f + 3f;
        if (previous < 0) {
            invalidate((int) (x - reach), (int) (y - reach),
                    (int) Math.ceil(x + reach), (int) Math.ceil(y + reach));
        } else {
            final float fromX = active.x(previous);
            final float fromY = active.y(previous);
            invalidate((int) (Math.min(fromX, x) - reach),
                    (int) (Math.min(fromY, y) - reach),
                    (int) Math.ceil(Math.max(fromX, x) + reach),
                    (int) Math.ceil(Math.max(fromY, y) + reach));
        }
    }

    private void renderStroke(Stroke stroke) {
        if (stroke.size() == 0) return;
        if (stroke.size() == 1) {
            configure(stroke, stroke.width(0));
            tiles.drawPoint(stroke.x(0), stroke.y(0), stroke.width(0), paint, stroke.eraser);
            resetPaint();
            return;
        }
        for (int index = 1; index < stroke.size(); index++) {
            configure(stroke, (stroke.width(index - 1) + stroke.width(index)) * 0.5f);
            tiles.drawLine(stroke.x(index - 1), stroke.y(index - 1),
                    stroke.x(index), stroke.y(index), paint, stroke.eraser);
            resetPaint();
        }
    }

    private void drawSegment(Stroke stroke, int previous) {
        final int current = stroke.size() - 1;
        if (current < 0) return;
        if (previous < 0) {
            configure(stroke, stroke.width(current));
            tiles.drawPoint(stroke.x(current), stroke.y(current),
                    stroke.width(current), paint, stroke.eraser);
        } else {
            configure(stroke, (stroke.width(previous) + stroke.width(current)) * 0.5f);
            tiles.drawLine(stroke.x(previous), stroke.y(previous),
                    stroke.x(current), stroke.y(current), paint, stroke.eraser);
        }
        resetPaint();
    }

    private void configure(Stroke stroke, float width) {
        paint.setStrokeWidth(width);
        paint.setColor(stroke.color);
        paint.setXfermode(stroke.eraser ? clear : null);
    }

    private void resetPaint() {
        paint.setXfermode(null);
    }

    private static final class TileCache {
        private static final int TILE_SIZE = 256;
        private final SparseArray<Tile> entries = new SparseArray<>();
        private int width;
        private int height;
        private int columns;

        void resize(int newWidth, int newHeight) {
            if (width == newWidth && height == newHeight) return;
            clear();
            width = Math.max(0, newWidth);
            height = Math.max(0, newHeight);
            columns = (width + TILE_SIZE - 1) / TILE_SIZE;
        }

        void clear() {
            for (int index = 0; index < entries.size(); index++) {
                entries.valueAt(index).bitmap.recycle();
            }
            entries.clear();
        }

        void draw(Canvas destination, Rect damage) {
            if (columns == 0 || width == 0 || height == 0) return;
            final int firstX = tileFor(Math.max(0, damage.left));
            final int firstY = tileFor(Math.max(0, damage.top));
            final int lastX = tileFor(Math.min(width - 1, Math.max(0, damage.right - 1)));
            final int lastY = tileFor(Math.min(height - 1, Math.max(0, damage.bottom - 1)));
            for (int y = firstY; y <= lastY; y++) {
                for (int x = firstX; x <= lastX; x++) {
                    final Tile tile = entries.get(key(x, y));
                    if (tile != null) destination.drawBitmap(tile.bitmap, tile.left, tile.top, null);
                }
            }
        }

        void drawPoint(float x, float y, float width, Paint paint, boolean eraser) {
            drawPrimitive(x, y, x, y, width, paint, eraser, true);
        }

        void drawLine(float fromX, float fromY, float toX, float toY,
                Paint paint, boolean eraser) {
            drawPrimitive(fromX, fromY, toX, toY, paint.getStrokeWidth(), paint, eraser, false);
        }

        private void drawPrimitive(float fromX, float fromY, float toX, float toY,
                float strokeWidth, Paint paint, boolean eraser, boolean point) {
            if (columns == 0 || width == 0 || height == 0) return;
            final float reach = strokeWidth / 2f + 3f;
            if (Math.max(fromX, toX) + reach < 0f || Math.max(fromY, toY) + reach < 0f
                    || Math.min(fromX, toX) - reach >= width
                    || Math.min(fromY, toY) - reach >= height) return;
            final int firstX = tileFor(clamp((int) Math.floor(
                    Math.min(fromX, toX) - reach), 0, width - 1));
            final int firstY = tileFor(clamp((int) Math.floor(
                    Math.min(fromY, toY) - reach), 0, height - 1));
            final int lastX = tileFor(clamp((int) Math.ceil(
                    Math.max(fromX, toX) + reach), 0, width - 1));
            final int lastY = tileFor(clamp((int) Math.ceil(
                    Math.max(fromY, toY) + reach), 0, height - 1));
            for (int tileY = firstY; tileY <= lastY; tileY++) {
                for (int tileX = firstX; tileX <= lastX; tileX++) {
                    Tile tile = entries.get(key(tileX, tileY));
                    if (tile == null) {
                        if (eraser) continue;
                        tile = create(tileX, tileY);
                    }
                    if (point) {
                        tile.canvas.drawPoint(fromX - tile.left, fromY - tile.top, paint);
                    } else {
                        tile.canvas.drawLine(fromX - tile.left, fromY - tile.top,
                                toX - tile.left, toY - tile.top, paint);
                    }
                }
            }
        }

        private Tile create(int tileX, int tileY) {
            final int left = tileX * TILE_SIZE;
            final int top = tileY * TILE_SIZE;
            final Bitmap bitmap = Bitmap.createBitmap(Math.min(TILE_SIZE, width - left),
                    Math.min(TILE_SIZE, height - top), Bitmap.Config.ARGB_8888);
            bitmap.eraseColor(Color.TRANSPARENT);
            final Tile tile = new Tile(left, top, bitmap);
            entries.put(key(tileX, tileY), tile);
            return tile;
        }

        private int key(int x, int y) { return y * columns + x; }
        private static int tileFor(int coordinate) { return coordinate / TILE_SIZE; }
        private static int clamp(int value, int minimum, int maximum) {
            return Math.max(minimum, Math.min(maximum, value));
        }
    }

    private static final class Tile {
        final int left;
        final int top;
        final Bitmap bitmap;
        final Canvas canvas;

        Tile(int left, int top, Bitmap bitmap) {
            this.left = left;
            this.top = top;
            this.bitmap = bitmap;
            canvas = new Canvas(bitmap);
        }
    }
}
