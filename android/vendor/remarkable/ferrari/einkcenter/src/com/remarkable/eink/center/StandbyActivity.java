// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Picks and identifies the image shown while the device is in standby. */
public final class StandbyActivity extends Activity {
    private static final String TAG = "EinkCenter";
    private static final int PICK_IMAGE = 1;

    private static final int THUMBNAIL_WIDTH = 270;
    /** Fixed paths agreed with rm-androidd; no guest-supplied path crosses RPC. */
    static final String UPLOAD_NAME = "standby.raw";
    static final String PREVIEW_NAME = "standby-preview.raw";
    static final String THUMBNAIL_NAME = "standby-thumbnail.png";

    private final ExecutorService io = Executors.newSingleThreadExecutor();
    private TextView status;
    private ImageView thumbnail;
    private Button clear;
    private int panelWidth;
    private int panelHeight;
    private int panelStride;
    private int thumbnailHeight;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        final Rect panel = getSystemService(WindowManager.class)
                .getMaximumWindowMetrics().getBounds();
        panelWidth = panel.width();
        panelHeight = panel.height();
        panelStride = panelWidth * 4;
        thumbnailHeight = Math.max(1,
                Math.round(THUMBNAIL_WIDTH * (float) panelHeight / panelWidth));
        setContentView(R.layout.activity_standby);
        status = findViewById(R.id.standby_status);
        thumbnail = findViewById(R.id.standby_thumbnail);
        clear = findViewById(R.id.standby_clear);
        status.setText(R.string.standby_loading);

        final Button choose = findViewById(R.id.standby_choose);
        choose.setOnClickListener(view -> {
            final Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("image/*");
            try {
                startActivityForResult(pick, PICK_IMAGE);
            } catch (Exception error) {
                status.setText(R.string.standby_no_picker);
            }
        });
        clear.setOnClickListener(view -> clearSelection());
        refreshSelection();
    }

    @Override protected void onDestroy() {
        io.shutdown();
        super.onDestroy();
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_IMAGE || result != RESULT_OK || data == null ||
                data.getData() == null) return;
        final Uri source = data.getData();
        status.setText(R.string.standby_working);
        io.execute(() -> {
            final Bitmap selected = store(source);
            runOnUiThread(() -> {
                if (selected == null) {
                    status.setText(R.string.standby_failed);
                } else {
                    showSelection(true, selected, R.string.standby_stored);
                }
            });
        });
    }

    private void refreshSelection() {
        io.execute(() -> {
            final Boolean configured = HostControl.hasStandbyImage();
            if (configured == null) {
                runOnUiThread(() -> status.setText(R.string.standby_failed));
                return;
            }
            if (!configured) {
                deleteLocalPreviews();
                runOnUiThread(() -> showSelection(
                        false, null, R.string.standby_default_selected));
                return;
            }

            Bitmap selected = BitmapFactory.decodeFile(
                    new File(getFilesDir(), THUMBNAIL_NAME).getAbsolutePath());
            if (selected == null && HostControl.fetchStandbyImage()) {
                selected = thumbnailFromRaw(new File(getFilesDir(), PREVIEW_NAME));
                if (selected != null) saveThumbnail(selected);
            }
            new File(getFilesDir(), PREVIEW_NAME).delete();
            final Bitmap shown = selected;
            runOnUiThread(() -> showSelection(
                    true, shown, R.string.standby_custom_selected));
        });
    }

    private void clearSelection() {
        status.setText(R.string.standby_clearing);
        clear.setEnabled(false);
        io.execute(() -> {
            final boolean cleared = HostControl.clearStandbyImage();
            if (cleared) deleteLocalPreviews();
            runOnUiThread(() -> {
                if (cleared) {
                    showSelection(false, null, R.string.standby_cleared);
                } else {
                    clear.setEnabled(true);
                    status.setText(R.string.standby_clear_failed);
                }
            });
        });
    }

    private void showSelection(boolean custom, Bitmap selected, int message) {
        clear.setEnabled(custom);
        if (custom && selected != null) {
            thumbnail.setScaleType(ImageView.ScaleType.FIT_CENTER);
            thumbnail.setImageBitmap(selected);
        } else {
            thumbnail.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
            thumbnail.setImageResource(R.drawable.ic_standby_screen);
        }
        status.setText(message);
    }

    /** Decode, fit to the panel, create the visible thumbnail, and atomically
     * hand one complete panel frame to the host. */
    private Bitmap store(Uri source) {
        Bitmap decoded = null;
        Bitmap frame = null;
        try {
            decoded = decode(source);
            if (decoded == null) return null;
            frame = fitToPanel(decoded);
            final Bitmap selected = Bitmap.createScaledBitmap(
                    frame, THUMBNAIL_WIDTH, thumbnailHeight, true);
            if (!writeUpload(frame) || !HostControl.commitStandbyImage()) {
                selected.recycle();
                return null;
            }
            saveThumbnail(selected);
            return selected;
        } catch (Throwable error) {
            Log.w(TAG, "standby image failed: " + error.getMessage());
            return null;
        } finally {
            if (frame != null) frame.recycle();
            if (decoded != null) decoded.recycle();
        }
    }

    private Bitmap decode(Uri source) throws Exception {
        // Downsample while decoding: a full-resolution photo would otherwise
        // be a large allocation on a device with a deliberately small heap.
        final BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        try (InputStream in = getContentResolver().openInputStream(source)) {
            BitmapFactory.decodeStream(in, null, bounds);
        }
        int sample = 1;
        while (bounds.outWidth / (sample * 2) >= panelWidth &&
                bounds.outHeight / (sample * 2) >= panelHeight) sample *= 2;
        final BitmapFactory.Options options = new BitmapFactory.Options();
        options.inSampleSize = sample;
        options.inPreferredConfig = Bitmap.Config.ARGB_8888;
        try (InputStream in = getContentResolver().openInputStream(source)) {
            return BitmapFactory.decodeStream(in, null, options);
        }
    }

    /** Centre-crop onto a white page, preserving aspect ratio. */
    private Bitmap fitToPanel(Bitmap source) {
        final Bitmap frame = Bitmap.createBitmap(
                panelWidth, panelHeight, Bitmap.Config.ARGB_8888);
        final Canvas canvas = new Canvas(frame);
        canvas.drawColor(Color.WHITE);
        final float scale = Math.max((float) panelWidth / source.getWidth(),
                                     (float) panelHeight / source.getHeight());
        final int drawWidth = Math.round(source.getWidth() * scale);
        final int drawHeight = Math.round(source.getHeight() * scale);
        final int left = (panelWidth - drawWidth) / 2;
        final int top = (panelHeight - drawHeight) / 2;
        final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
        canvas.drawBitmap(source, null,
                new Rect(left, top, left + drawWidth, top + drawHeight), paint);
        return frame;
    }

    private boolean writeUpload(Bitmap frame) throws Exception {
        final File upload = new File(getFilesDir(), UPLOAD_NAME);
        final File temporary = new File(getFilesDir(), UPLOAD_NAME + ".next");
        temporary.delete();
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write(toPanelBytes(frame));
            out.getFD().sync();
        }
        upload.delete();
        if (!temporary.renameTo(upload)) return false;
        // The host daemon reads this fixed location from outside the container.
        return upload.setReadable(true, false);
    }

    private void saveThumbnail(Bitmap selected) {
        final File stored = new File(getFilesDir(), THUMBNAIL_NAME);
        final File temporary = new File(getFilesDir(), THUMBNAIL_NAME + ".next");
        temporary.delete();
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            if (!selected.compress(Bitmap.CompressFormat.PNG, 100, out)) return;
            out.getFD().sync();
        } catch (Exception error) {
            Log.w(TAG, "could not cache standby thumbnail: " + error.getMessage());
            temporary.delete();
            return;
        }
        stored.delete();
        if (!temporary.renameTo(stored)) temporary.delete();
    }

    /** Downsample the host's panel-order BGRA frame directly. This avoids a
     * second 14 MiB full-resolution Bitmap merely to draw a small thumbnail. */
    private Bitmap thumbnailFromRaw(File raw) {
        if (raw.length() != (long) panelStride * panelHeight) return null;
        final int[] pixels = new int[THUMBNAIL_WIDTH * thumbnailHeight];
        final byte[] row = new byte[panelStride];
        try (RandomAccessFile input = new RandomAccessFile(raw, "r")) {
            for (int y = 0; y < thumbnailHeight; ++y) {
                final int sourceY = Math.min(panelHeight - 1,
                        y * panelHeight / thumbnailHeight);
                input.seek((long) sourceY * panelStride);
                input.readFully(row);
                for (int x = 0; x < THUMBNAIL_WIDTH; ++x) {
                    final int sourceX = Math.min(panelWidth - 1,
                            x * panelWidth / THUMBNAIL_WIDTH);
                    final int offset = sourceX * 4;
                    pixels[y * THUMBNAIL_WIDTH + x] = Color.rgb(
                            row[offset + 2] & 0xff,
                            row[offset + 1] & 0xff,
                            row[offset] & 0xff);
                }
            }
            return Bitmap.createBitmap(pixels, THUMBNAIL_WIDTH,
                    thumbnailHeight, Bitmap.Config.ARGB_8888);
        } catch (Exception error) {
            Log.w(TAG, "could not read standby thumbnail source: " + error.getMessage());
            return null;
        }
    }

    private void deleteLocalPreviews() {
        new File(getFilesDir(), THUMBNAIL_NAME).delete();
        new File(getFilesDir(), THUMBNAIL_NAME + ".next").delete();
        new File(getFilesDir(), PREVIEW_NAME).delete();
        new File(getFilesDir(), UPLOAD_NAME).delete();
        new File(getFilesDir(), UPLOAD_NAME + ".next").delete();
    }

    /** ARGB_8888 is R,G,B,A in memory; the panel pipeline carries BGRA
     *  (HAL_PIXEL_FORMAT_BGRA_8888), so red and blue are swapped here. */
    private byte[] toPanelBytes(Bitmap frame) {
        final ByteBuffer buffer = ByteBuffer.allocate(panelWidth * panelHeight * 4);
        buffer.order(ByteOrder.nativeOrder());
        frame.copyPixelsToBuffer(buffer);
        final byte[] bytes = buffer.array();
        for (int i = 0; i < bytes.length; i += 4) {
            final byte red = bytes[i];
            bytes[i] = bytes[i + 2];
            bytes[i + 2] = red;
        }
        return bytes;
    }
}
