// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inkpad;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.util.AttributeSet;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

import java.util.List;

/** The drawing surface.
 *
 *  Stroke geometry is rasterized once into sparse 256-pixel tiles. A pen
 *  movement changes one or two tiles and onDraw copies only tiles intersecting
 *  the software Canvas damage clip. Long strokes and dense pages therefore do
 *  not make every new sample replay all preceding geometry.
 */
public final class PadView extends View {

    /** Reports input statistics and the exact sample watermark included by a
     *  completed View draw. */
    interface StrokeListener {
        void onStrokeFinished(String toolName, float peakPressure, int samples,
                float samplesPerSecond);
        void onFrameRendered(long sampleTimeNs, long frameReadyTimeNs,
                long drawDurationNs, int samples);
    }

    private static final int PAPER = Color.WHITE;
    /** Finger contact is ignored for this long after the pen is seen, so a
     *  resting hand does not draw. The pen reports continuously while it is
     *  near the glass, so this only has to outlast the gap between samples. */
    private static final long PALM_REJECT_MS = 2000L;

    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Rect clip = new Rect();
    private final TileCache tiles = new TileCache();

    private Sketchbook sketchbook;
    private StrokeListener strokeListener;

    private int penColor = Color.BLACK;
    private float baseWidth = 6f;
    private boolean eraserSelected;

    private Stroke active;
    private int activePointer = MotionEvent.INVALID_POINTER_ID;
    private long lastStylusAt;

    private long strokeStartedAt;
    private int strokeSamples;
    private float strokePeakPressure;
    private String strokeTool = "";

    // MotionEvent and System.nanoTime share CLOCK_MONOTONIC. Publishing both
    // lets displayd identify the first HWC frame that contains this sample.
    private long latestRasterizedSampleNs;
    private long rasterizedGeneration;
    private long publishedGeneration;
    private int unpublishedSamples;

    public PadView(Context context, AttributeSet attributes) {
        super(context, attributes);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeJoin(Paint.Join.ROUND);
        setBackgroundColor(PAPER);
    }

    void setSketchbook(Sketchbook sketchbook) {
        this.sketchbook = sketchbook;
        rebuildPage();
    }

    void setStrokeListener(StrokeListener listener) {
        strokeListener = listener;
    }

    void setPenColor(int color) {
        penColor = color;
        eraserSelected = false;
    }

    void setBaseWidth(float width) {
        baseWidth = width;
    }

    void setEraserSelected(boolean selected) {
        eraserSelected = selected;
    }

    boolean isEraserSelected() {
        return eraserSelected;
    }

    int penColor() {
        return penColor;
    }

    float baseWidth() {
        return baseWidth;
    }

    /** This view's rectangle in panel pixels, for the host ink daemon, which
     *  works in panel coordinates rather than view-local ones. */
    Rect panelBounds() {
        final int[] origin = new int[2];
        getLocationOnScreen(origin);
        return new Rect(origin[0], origin[1], origin[0] + getWidth(), origin[1] + getHeight());
    }

    /** Rebuilds only for page-level mutations (undo, clear, navigation). Pen
     *  samples themselves are appended directly to the tile cache. */
    void rebuildPage() {
        tiles.resize(getWidth(), getHeight());
        tiles.clear();
        if (sketchbook != null && getWidth() > 0 && getHeight() > 0) {
            final List<Stroke> page = sketchbook.currentPage();
            for (int index = 0; index < page.size(); index++) {
                renderStrokeToTiles(page.get(index));
            }
        }
        latestRasterizedSampleNs = 0L;
        rasterizedGeneration = 0L;
        publishedGeneration = 0L;
        unpublishedSamples = 0;
        invalidate();
    }

    @Override
    protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        rebuildPage();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        final long drawStartedNs = System.nanoTime();
        super.onDraw(canvas);
        if (sketchbook == null || !canvas.getClipBounds(clip)) return;
        tiles.draw(canvas, clip);
        final long frameReadyNs = System.nanoTime();
        if (strokeListener != null && rasterizedGeneration > publishedGeneration) {
            final long committed = latestRasterizedSampleNs;
            final int samples = unpublishedSamples;
            publishedGeneration = rasterizedGeneration;
            unpublishedSamples = 0;
            strokeListener.onFrameRendered(committed, frameReadyNs,
                    frameReadyNs - drawStartedNs, samples);
        }
    }

    private void renderStrokeToTiles(Stroke stroke) {
        paint.setColor(stroke.eraser ? PAPER : stroke.color);
        final int count = stroke.size();
        if (count == 0) return;
        if (count == 1) {
            paint.setStrokeWidth(stroke.width(0));
            tiles.drawPoint(stroke.x(0), stroke.y(0), stroke.width(0), paint,
                    stroke.eraser);
            return;
        }
        for (int index = 1; index < count; index++) {
            paint.setStrokeWidth((stroke.width(index - 1) + stroke.width(index)) * 0.5f);
            tiles.drawLine(stroke.x(index - 1), stroke.y(index - 1),
                    stroke.x(index), stroke.y(index), paint, stroke.eraser);
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (sketchbook == null) return false;
        final int action = event.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN: {
                if (!accepts(event, 0)) return false;
                activePointer = event.getPointerId(0);
                beginStroke(event, 0);
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                if (active == null) return false;
                final int pointer = event.findPointerIndex(activePointer);
                if (pointer < 0) return false;
                // Batched samples arrive as history; using them is the
                // difference between a smooth line and a polygon.
                for (int index = 0; index < event.getHistorySize(); index++) {
                    extendStroke(event.getHistoricalX(pointer, index),
                            event.getHistoricalY(pointer, index),
                            widthFor(event, pointer, event.getHistoricalPressure(pointer, index)),
                            event.getHistoricalPressure(pointer, index),
                            event.getHistoricalEventTimeNano(index));
                }
                extendStroke(event.getX(pointer), event.getY(pointer),
                        widthFor(event, pointer, event.getPressure(pointer)),
                        event.getPressure(pointer), event.getEventTimeNano());
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (active == null) return false;
                final int pointer = event.findPointerIndex(activePointer);
                if (pointer >= 0) {
                    extendStroke(event.getX(pointer), event.getY(pointer),
                            widthFor(event, pointer, event.getPressure(pointer)),
                            event.getPressure(pointer), event.getEventTimeNano());
                }
                finishStroke();
                return true;
            }
            default:
                return super.onTouchEvent(event);
        }
    }

    /** Decides whether this contact should draw, and remembers the pen. */
    private boolean accepts(MotionEvent event, int pointerIndex) {
        final int tool = event.getToolType(pointerIndex);
        if (tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_ERASER) {
            lastStylusAt = event.getEventTime();
            return true;
        }
        // Finger drawing stays available when no pen is in play, because on a
        // device with no pen to hand it is the only way to test anything.
        return event.getEventTime() - lastStylusAt > PALM_REJECT_MS;
    }

    private void beginStroke(MotionEvent event, int pointerIndex) {
        final int tool = event.getToolType(pointerIndex);
        // The pen's eraser end erases whatever the toolbar says, which is what
        // anyone who has turned a pencil over expects.
        final boolean erasing = eraserSelected || tool == MotionEvent.TOOL_TYPE_ERASER;
        active = new Stroke(penColor, erasing);
        sketchbook.currentPage().add(active);

        strokeStartedAt = event.getEventTime();
        strokeSamples = 0;
        strokePeakPressure = 0f;
        strokeTool = nameFor(tool);

        extendStroke(event.getX(pointerIndex), event.getY(pointerIndex),
                widthFor(event, pointerIndex, event.getPressure(pointerIndex)),
                event.getPressure(pointerIndex), event.getEventTimeNano());
    }

    private void extendStroke(float x, float y, float width, float pressure,
            long eventTimeNs) {
        if (active == null) return;
        final int previous = active.size() - 1;
        active.add(x, y, width);
        strokeSamples++;
        strokePeakPressure = Math.max(strokePeakPressure, pressure);
        latestRasterizedSampleNs = Math.max(latestRasterizedSampleNs, eventTimeNs);
        rasterizedGeneration++;
        unpublishedSamples++;

        paint.setColor(active.eraser ? PAPER : active.color);
        if (previous < 0) {
            paint.setStrokeWidth(width);
            tiles.drawPoint(x, y, width, paint, active.eraser);
        } else {
            paint.setStrokeWidth((active.width(previous) + width) * 0.5f);
            tiles.drawLine(active.x(previous), active.y(previous), x, y,
                    paint, active.eraser);
        }

        // Invalidate only the segment just added, padded by the nib.
        final float previousWidth = previous < 0 ? width : active.width(previous);
        final float reach = Math.max(Math.max(width, previousWidth), baseWidth) / 2f + 2f;
        if (previous < 0) {
            invalidate((int) (x - reach), (int) (y - reach),
                    (int) Math.ceil(x + reach), (int) Math.ceil(y + reach));
            return;
        }
        final float fromX = active.x(previous);
        final float fromY = active.y(previous);
        invalidate((int) (Math.min(fromX, x) - reach),
                (int) (Math.min(fromY, y) - reach),
                (int) Math.ceil(Math.max(fromX, x) + reach),
                (int) Math.ceil(Math.max(fromY, y) + reach));
    }

    private void finishStroke() {
        final Stroke finished = active;
        active = null;
        activePointer = MotionEvent.INVALID_POINTER_ID;
        if (finished == null) return;
        // A stroke that never moved is a tap; keep it, it is a dot.
        if (strokeListener != null && strokeSamples > 0) {
            final long elapsed = Math.max(1L,
                    System.currentTimeMillis() - toWallClock(strokeStartedAt));
            strokeListener.onStrokeFinished(strokeTool, strokePeakPressure, strokeSamples,
                    strokeSamples * 1000f / elapsed);
        }
    }

    /** MotionEvent times share uptimeMillis' base, so a duration taken against
     *  the wall clock needs the offset removed. Only the elapsed time is used,
     *  so this is exact enough for a sample-rate readout. */
    private long toWallClock(long eventTime) {
        return System.currentTimeMillis()
                - (android.os.SystemClock.uptimeMillis() - eventTime);
    }

    private float widthFor(MotionEvent event, int pointerIndex, float pressure) {
        final int tool = event.getToolType(pointerIndex);
        if (tool != MotionEvent.TOOL_TYPE_STYLUS && tool != MotionEvent.TOOL_TYPE_ERASER) {
            return baseWidth;
        }
        if (pressure <= 0f) return baseWidth;
        final float scale = 0.45f + 1.05f * Math.min(pressure, 1f);
        return baseWidth * Math.max(0.35f, Math.min(1.7f, scale));
    }

    private static String nameFor(int toolType) {
        switch (toolType) {
            case MotionEvent.TOOL_TYPE_STYLUS: return "pen";
            case MotionEvent.TOOL_TYPE_ERASER: return "eraser";
            case MotionEvent.TOOL_TYPE_FINGER: return "finger";
            case MotionEvent.TOOL_TYPE_MOUSE: return "mouse";
            default: return "unknown";
        }
    }

    /** Sparse page backing store. White eraser strokes never allocate a new
     *  empty tile, so a mostly blank page stays cheap. */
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
            for (int tileY = firstY; tileY <= lastY; tileY++) {
                for (int tileX = firstX; tileX <= lastX; tileX++) {
                    final Tile tile = entries.get(key(tileX, tileY));
                    if (tile != null) {
                        destination.drawBitmap(tile.bitmap, tile.left, tile.top, null);
                    }
                }
            }
        }

        void drawPoint(float x, float y, float width, Paint paint, boolean eraser) {
            drawPrimitive(x, y, x, y, width, paint, eraser, true);
        }

        void drawLine(float fromX, float fromY, float toX, float toY,
                Paint paint, boolean eraser) {
            drawPrimitive(fromX, fromY, toX, toY, paint.getStrokeWidth(),
                    paint, eraser, false);
        }

        private void drawPrimitive(float fromX, float fromY, float toX, float toY,
                float strokeWidth, Paint paint, boolean eraser, boolean point) {
            if (columns == 0 || width == 0 || height == 0) return;
            final float reach = strokeWidth / 2f + 2f;
            if (Math.max(fromX, toX) + reach < 0f ||
                    Math.max(fromY, toY) + reach < 0f ||
                    Math.min(fromX, toX) - reach >= width ||
                    Math.min(fromY, toY) - reach >= height) return;
            final int firstX = tileFor(clamp(
                    (int) Math.floor(Math.min(fromX, toX) - reach), 0, width - 1));
            final int firstY = tileFor(clamp(
                    (int) Math.floor(Math.min(fromY, toY) - reach), 0, height - 1));
            final int lastX = tileFor(clamp(
                    (int) Math.ceil(Math.max(fromX, toX) + reach), 0, width - 1));
            final int lastY = tileFor(clamp(
                    (int) Math.ceil(Math.max(fromY, toY) + reach), 0, height - 1));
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
            final Bitmap bitmap = Bitmap.createBitmap(
                    Math.min(TILE_SIZE, width - left),
                    Math.min(TILE_SIZE, height - top), Bitmap.Config.ARGB_8888);
            bitmap.eraseColor(PAPER);
            final Tile tile = new Tile(left, top, bitmap);
            entries.put(key(tileX, tileY), tile);
            return tile;
        }

        private int key(int tileX, int tileY) {
            return tileY * columns + tileX;
        }

        private static int tileFor(int coordinate) {
            return coordinate / TILE_SIZE;
        }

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
