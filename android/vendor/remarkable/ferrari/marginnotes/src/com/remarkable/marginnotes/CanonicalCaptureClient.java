// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

import android.graphics.Bitmap;
import android.graphics.Rect;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Reads a bounded RGB565 crop of displayd's existing canonical frame.
 *
 * This deliberately does not call SurfaceControl.captureDisplay(): every such
 * capture allocates a GPU HardwareBuffer which this GC600/SurfaceFlinger stack
 * keeps pinned long after Java closes it. The host already owns an exact,
 * cacheable scene for panel diffing, so the permission-scoped Margin Notes service
 * reads that copy without asking the guest GPU to render or retain anything.
 */
final class CanonicalCaptureClient {
    private static final String TAG = "MarginNotesCapture";
    private static final String SOCKET = "/dev/remarkable/display-snapshot.sock";
    private static final int MAGIC = 0x50534D52;
    private static final short VERSION = 1;
    private static final int HEADER_BYTES = 32;
    private static final int FORMAT_RGB565 = 3;
    /** Safety cap, not a device geometry assertion. Both supported full-panel
     * RGB565 frames are well below this bound. */
    private static final int MAX_PAYLOAD = 32 * 1024 * 1024;

    private CanonicalCaptureClient() {}

    static Bitmap capture(Rect source, int outputWidth, int outputHeight) {
        if (source == null || source.width() <= 0 || source.height() <= 0
                || outputWidth <= 0 || outputHeight <= 0) return null;
        final LocalSocket socket = new LocalSocket();
        try {
            socket.connect(new LocalSocketAddress(
                    SOCKET, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(1_500);

            final ByteBuffer request = ByteBuffer.allocate(HEADER_BYTES)
                    .order(ByteOrder.LITTLE_ENDIAN);
            request.putInt(MAGIC);
            request.putShort(VERSION);
            request.putShort((short) HEADER_BYTES);
            request.putInt(source.left);
            request.putInt(source.top);
            request.putInt(source.width());
            request.putInt(source.height());
            request.putInt(outputWidth);
            request.putInt(outputHeight);
            final OutputStream output = socket.getOutputStream();
            output.write(request.array());
            output.flush();

            final byte[] headerBytes = new byte[HEADER_BYTES];
            readFully(socket.getInputStream(), headerBytes);
            final ByteBuffer response = ByteBuffer.wrap(headerBytes)
                    .order(ByteOrder.LITTLE_ENDIAN);
            if (response.getInt() != MAGIC || response.getShort() != VERSION
                    || response.getShort() != HEADER_BYTES) {
                throw new IOException("invalid canonical-capture response");
            }
            final int status = response.getInt();
            final int format = response.getInt();
            final int width = response.getInt();
            final int height = response.getInt();
            final int stride = response.getInt();
            final int payloadBytes = response.getInt();
            final long expected = (long) width * height * 2L;
            if (status != 0 || format != FORMAT_RGB565 || width != outputWidth
                    || height != outputHeight || stride != width * 2
                    || payloadBytes != expected || payloadBytes <= 0
                    || payloadBytes > MAX_PAYLOAD) {
                throw new IOException("canonical-capture rejected: status=" + status);
            }
            final byte[] pixels = new byte[payloadBytes];
            readFully(socket.getInputStream(), pixels);
            final Bitmap bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.RGB_565);
            bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(pixels).order(ByteOrder.nativeOrder()));
            return bitmap;
        } catch (IOException | RuntimeException error) {
            Log.w(TAG, "canonical frame capture failed", error);
            return null;
        } finally {
            try {
                socket.close();
            } catch (IOException ignored) {
                // The capture has already completed or failed.
            }
        }
    }

    private static void readFully(InputStream input, byte[] bytes) throws IOException {
        int offset = 0;
        while (offset < bytes.length) {
            final int count = input.read(bytes, offset, bytes.length - offset);
            if (count < 0) throw new EOFException("short canonical-capture response");
            offset += count;
        }
    }
}
