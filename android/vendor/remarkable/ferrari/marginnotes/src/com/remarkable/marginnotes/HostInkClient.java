// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.marginnotes;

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

/** Explicit-commit client for rm-inkd's speculative pen layer. */
final class HostInkClient {
    private static final String TAG = "MarginNotes";
    private static final String SOCKET = "/dev/remarkable/ink-control.sock";
    private static final String OWNER = "margin-notes";
    private static final AtomicLong NEXT_ID = new AtomicLong(1);

    private HostInkClient() {}

    static boolean enable(Rect bounds, int brushWidth) {
        if (bounds == null || bounds.isEmpty()) return false;
        try {
            // A write overlay is an explicit replacement for pen-refresh.
            // Clear the host arbiter synchronously before requesting the
            // predictive lease so the two modes never overlap even briefly.
            final JSONObject penRefresh = new JSONObject();
            penRefresh.put("enabled", 0);
            if (call("ink.penRefresh", penRefresh) == null) return false;
            final JSONObject params = new JSONObject();
            params.put("x", bounds.left);
            params.put("y", bounds.top);
            params.put("width", bounds.width());
            params.put("height", bounds.height());
            params.put("brushWidth", Math.max(1, Math.min(32, brushWidth)));
            params.put("rgba", 0xff000000L);
            params.put("frameCommits", 1);
            params.put("owner", OWNER);
            return call("ink.enable", params) != null;
        } catch (Exception error) {
            Log.w(TAG, "could not enable predictive ink", error);
            return false;
        }
    }

    static boolean disable() {
        try {
            final JSONObject params = new JSONObject();
            params.put("owner", OWNER);
            return call("ink.disable", params) != null;
        } catch (Exception error) {
            Log.w(TAG, "could not disable predictive ink", error);
            return false;
        }
    }

    static boolean frameCommit(long sampleTimeNs, long frameReadyTimeNs,
            long drawDurationNs, int samples) {
        try {
            final JSONObject params = new JSONObject();
            params.put("sampleTimeNs", sampleTimeNs);
            params.put("frameReadyTimeNs", frameReadyTimeNs);
            params.put("drawDurationNs", Math.max(0L, drawDurationNs));
            params.put("samples", Math.max(0, samples));
            params.put("owner", OWNER);
            return call("ink.frameCommit", params) != null;
        } catch (Exception error) {
            Log.w(TAG, "predictive frame commit failed", error);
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
            socket.connect(new LocalSocketAddress(
                    SOCKET, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(2_000);
            final OutputStream output = socket.getOutputStream();
            output.write((request.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            output.flush();
            final BufferedReader reader = new BufferedReader(new InputStreamReader(
                    socket.getInputStream(), StandardCharsets.UTF_8));
            final String line = reader.readLine();
            if (line == null) throw new IllegalStateException("host closed ink socket");
            final JSONObject response = new JSONObject(line);
            if (response.has("error")) {
                throw new IllegalStateException(response.getJSONObject("error")
                        .optString("message", "request refused"));
            }
            return response.optJSONObject("result");
        }
    }
}
