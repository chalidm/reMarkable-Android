// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.os.StrictMode;
import android.view.MotionEvent;
import android.view.View;
import org.json.JSONObject;

final class InkCanvas extends View {
    private static final String SOCKET = "/dev/remarkable/ink-control.sock";
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();

    InkCanvas(Context context) {
        super(context);
        paint.setColor(Color.BLACK);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(3f);
        paint.setStrokeCap(Paint.Cap.ROUND);
        setBackgroundColor(Color.WHITE);
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        post(() -> {
            try {
                JSONObject params = new JSONObject();
                params.put("x", 0).put("y", 0).put("width", getWidth()).put("height", getHeight());
                params.put("brushWidth", 3).put("rgba", 0xff000000L);
                params.put("owner", "companion");
                HostRpc.call(SOCKET, "ink.enable", params);
            } catch (Exception ignored) { }
        });
    }

    @Override protected void onDetachedFromWindow() {
        new Thread(() -> {
            try {
                JSONObject params = new JSONObject();
                params.put("owner", "companion");
                HostRpc.call(SOCKET, "ink.disable", params);
            }
            catch (Exception ignored) { }
        }).start();
        super.onDetachedFromWindow();
    }

    @Override public boolean onTouchEvent(MotionEvent event) {
        float x = event.getX();
        float y = event.getY();
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN: path.moveTo(x, y); invalidate(); return true;
            case MotionEvent.ACTION_MOVE:
                for (int index = 0; index < event.getHistorySize(); ++index)
                    path.lineTo(event.getHistoricalX(index), event.getHistoricalY(index));
                path.lineTo(x, y);
                paint.setStrokeWidth(Math.max(1f, 2f + event.getPressure() * 4f));
                invalidate(); return true;
            case MotionEvent.ACTION_UP: case MotionEvent.ACTION_CANCEL:
                path.lineTo(x, y); invalidate(); return true;
            default: return super.onTouchEvent(event);
        }
    }

    @Override protected void onDraw(Canvas canvas) { super.onDraw(canvas); canvas.drawPath(path, paint); }
}
