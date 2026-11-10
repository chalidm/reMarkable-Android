// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.graphics.Rect;
import android.graphics.RectF;

import com.remarkable.inkpad.Stroke;

import java.io.File;

/** Renders one saved annotation as background plus vector ink.
 *
 * The eraser is applied to a transparent ink plane, not painted white, so it
 * reveals the captured app screen exactly as it did in the live overlay.
 */
final class NotePreviewRenderer {
    private static final PorterDuffXfermode CLEAR =
            new PorterDuffXfermode(PorterDuff.Mode.CLEAR);

    private NotePreviewRenderer() {}

    static Bitmap render(NotePage page, int width, int height, boolean showBackground) {
        width = Math.max(1, width);
        height = Math.max(1, height);
        final Bitmap output = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        final Canvas destination = new Canvas(output);
        destination.drawColor(Color.WHITE);

        Bitmap background = null;
        if (showBackground && page.contextFile.isFile()) {
            background = decodeNear(page.contextFile, width, height);
            if (background != null) {
                destination.drawBitmap(background, null,
                        new Rect(0, 0, width, height), filteredPaint());
                background.recycle();
            }
        }

        final Bitmap ink = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        ink.eraseColor(Color.TRANSPARENT);
        final Canvas inkCanvas = new Canvas(ink);
        final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeJoin(Paint.Join.ROUND);
        final float scaleX = width / (float) Math.max(1, page.canvasWidth);
        final float scaleY = height / (float) Math.max(1, page.canvasHeight);
        final float widthScale = (scaleX + scaleY) * 0.5f;
        for (Stroke stroke : page.strokes) {
            drawStroke(inkCanvas, paint, stroke, scaleX, scaleY, widthScale);
        }
        destination.drawBitmap(ink, 0f, 0f, null);
        ink.recycle();
        return output;
    }

    private static void drawStroke(Canvas canvas, Paint paint, Stroke stroke,
            float scaleX, float scaleY, float widthScale) {
        if (stroke.size() == 0) return;
        paint.setColor(stroke.color);
        paint.setXfermode(stroke.eraser ? CLEAR : null);
        if (stroke.size() == 1) {
            paint.setStrokeWidth(Math.max(1f, stroke.width(0) * widthScale));
            canvas.drawPoint(stroke.x(0) * scaleX, stroke.y(0) * scaleY, paint);
        } else {
            for (int index = 1; index < stroke.size(); index++) {
                paint.setStrokeWidth(Math.max(1f,
                        (stroke.width(index - 1) + stroke.width(index))
                                * 0.5f * widthScale));
                canvas.drawLine(stroke.x(index - 1) * scaleX,
                        stroke.y(index - 1) * scaleY,
                        stroke.x(index) * scaleX,
                        stroke.y(index) * scaleY, paint);
            }
        }
        paint.setXfermode(null);
    }

    private static Bitmap decodeNear(File file, int targetWidth, int targetHeight) {
        final BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(file.getPath(), bounds);
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
        int sample = 1;
        while (bounds.outWidth / (sample * 2) >= targetWidth
                && bounds.outHeight / (sample * 2) >= targetHeight) {
            sample *= 2;
        }
        final BitmapFactory.Options options = new BitmapFactory.Options();
        options.inPreferredConfig = Bitmap.Config.RGB_565;
        options.inSampleSize = sample;
        return BitmapFactory.decodeFile(file.getPath(), options);
    }

    private static Paint filteredPaint() {
        return new Paint(Paint.FILTER_BITMAP_FLAG | Paint.DITHER_FLAG);
    }
}
