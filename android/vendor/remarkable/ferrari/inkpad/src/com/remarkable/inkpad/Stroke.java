// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inkpad;

import java.util.Arrays;

/** One continuous mark, stored as a flat run of (x, y, width) triples.
 *
 *  Width is per point rather than per stroke because the pen reports
 *  pressure, and a stroke that thins as it lifts is the clearest evidence
 *  that pressure is arriving at all. A flat float array keeps the allocation
 *  count at zero during a stroke, which matters here: this is the object
 *  being appended to at up to a couple of hundred samples a second.
 */
public final class Stroke {

    /** ARGB used to paint the mark. The eraser is the paper colour. */
    public final int color;
    /** Erasers are recorded so a saved page reloads with the same effect. */
    public final boolean eraser;

    private float[] points = new float[3 * 64];
    private int used;
    /** Kept as the stroke grows so redraws can skip strokes outside the
     *  damaged area without walking their points. */
    private float left = Float.MAX_VALUE;
    private float top = Float.MAX_VALUE;
    private float right = -Float.MAX_VALUE;
    private float bottom = -Float.MAX_VALUE;

    public Stroke(int color, boolean eraser) {
        this.color = color;
        this.eraser = eraser;
    }

    public void add(float x, float y, float width) {
        if (used + 3 > points.length) points = Arrays.copyOf(points, points.length * 2);
        points[used++] = x;
        points[used++] = y;
        points[used++] = width;
        final float reach = width / 2f + 1f;
        left = Math.min(left, x - reach);
        top = Math.min(top, y - reach);
        right = Math.max(right, x + reach);
        bottom = Math.max(bottom, y + reach);
    }

    public boolean intersects(int clipLeft, int clipTop, int clipRight, int clipBottom) {
        return right >= clipLeft && left <= clipRight && bottom >= clipTop && top <= clipBottom;
    }

    public int size() {
        return used / 3;
    }

    public float x(int index) {
        return points[index * 3];
    }

    public float y(int index) {
        return points[index * 3 + 1];
    }

    public float width(int index) {
        return points[index * 3 + 2];
    }

    /** The widest nib in the stroke, used to size invalidation rectangles. */
    public float widestWidth() {
        float widest = 0f;
        for (int index = 2; index < used; index += 3) widest = Math.max(widest, points[index]);
        return widest;
    }

    public float[] rawPoints() {
        return points;
    }

    public int rawLength() {
        return used;
    }

    public static Stroke fromRaw(int color, boolean eraser, float[] raw, int length) {
        final Stroke stroke = new Stroke(color, eraser);
        stroke.points = raw;
        stroke.used = length;
        // Rebuild the culling bounds. Without this every loaded stroke keeps
        // the inverted empty-bounds defaults, intersects() is always false,
        // and a reloaded page renders as blank in clip-culled views - which
        // reads to the user as their notes never having been saved.
        for (int index = 0; index + 2 < length; index += 3) {
            final float x = raw[index];
            final float y = raw[index + 1];
            final float reach = raw[index + 2] / 2f + 1f;
            stroke.left = Math.min(stroke.left, x - reach);
            stroke.top = Math.min(stroke.top, y - reach);
            stroke.right = Math.max(stroke.right, x + reach);
            stroke.bottom = Math.max(stroke.bottom, y + reach);
        }
        return stroke;
    }
}
