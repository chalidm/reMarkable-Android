// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.inkpad;

import android.graphics.Rect;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicLong;

/** Client for the host's low-latency ink daemon.
 *
 *  Android's own path to the panel is long: evdev, InputReader, the app, a
 *  frame, SurfaceFlinger, the composer, then the host display daemon. rm-inkd
 *  reads the pen device on the host directly and paints segments into the
 *  panel as they arrive, and the display daemon holds those segments until an
 *  Android frame newer than the stroke replaces them. Enabling it means the
 *  ink appears at host speed while the app's own rendering catches up
 *  underneath.
 *
 *  Every call blocks on a unix socket, so none of these may run on the main
 *  thread.
 */
final class HostInk {

    private static final String TAG = "InkPad";
    private static final String SOCKET = "/dev/remarkable/ink-control.sock";
    private static final AtomicLong NEXT_ID = new AtomicLong(1);

    /** The daemon refuses a brush outside this range. */
    private static final int MINIMUM_BRUSH = 1;
    private static final int MAXIMUM_BRUSH = 32;

    /** Starts host-side painting inside {@code bounds}, in panel pixels.
     *
     *  The daemon clips to this rectangle, which is what keeps pen movement
     *  over the toolbar from leaving marks on it. */
    static boolean enable(Rect bounds, int argb, int brushWidth) {
        try {
            final JSONObject params = new JSONObject();
            params.put("x", bounds.left);
            params.put("y", bounds.top);
            params.put("width", bounds.width());
            params.put("height", bounds.height());
            params.put("brushWidth", Math.max(MINIMUM_BRUSH, Math.min(MAXIMUM_BRUSH, brushWidth)));
            // Opt into commit-aware frame arbitration. Legacy clients that
            // omit this field retain the non-gating protocol-v2 behavior.
            params.put("frameCommits", 1);
            params.put("owner", "inkpad");
            // The daemon's field is named rgba but its documented default for
            // black is 0xff000000, so it reads bytes in Android's ARGB order.
            params.put("rgba", ((long) argb) & 0xffffffffL);
            call("ink.enable", params);
            return true;
        } catch (Exception problem) {
            Log.w(TAG, "host ink could not be enabled: " + problem);
            return false;
        }
    }

    static boolean disable() {
        try {
            final JSONObject params = new JSONObject();
            params.put("owner", "inkpad");
            call("ink.disable", params);
            return true;
        } catch (Exception problem) {
            Log.w(TAG, "host ink could not be disabled: " + problem);
            return false;
        }
    }

    /** Publishes the newest input sample copied by a completed onDraw. */
    static boolean frameCommit(long sampleTimeNs, long frameReadyTimeNs,
            long drawDurationNs, int samples) {
        try {
            final JSONObject params = new JSONObject();
            params.put("sampleTimeNs", sampleTimeNs);
            params.put("frameReadyTimeNs", frameReadyTimeNs);
            params.put("drawDurationNs", Math.max(0L, drawDurationNs));
            params.put("samples", Math.max(0, samples));
            params.put("owner", "inkpad");
            call("ink.frameCommit", params);
            return true;
        } catch (Exception problem) {
            // The host has a bounded fallback when a commit is missed. Keep
            // predictive ink enabled across one diagnostic-message failure.
            Log.w(TAG, "host ink frame commit failed: " + problem);
            return false;
        }
    }

    private static JSONObject call(String method, JSONObject params) throws Exception {
        final JSONObject request = new JSONObject();
        request.put("jsonrpc", "2.0");
        request.put("id", NEXT_ID.getAndIncrement());
        request.put("method", method);
        request.put("params", params);
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(SOCKET, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(2000);
            final OutputStream output = socket.getOutputStream();
            output.write((request + "\n").getBytes(StandardCharsets.UTF_8));
            output.flush();
            final BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            final String line = reader.readLine();
            if (line == null) throw new IllegalStateException("host closed the ink socket");
            final JSONObject response = new JSONObject(line);
            if (response.has("error")) {
                throw new IllegalStateException(response.getJSONObject("error").getString("message"));
            }
            return response.getJSONObject("result");
        }
    }

    private HostInk() {}
}
