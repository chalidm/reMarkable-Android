// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.graphics.Rect;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicLong;
import org.json.JSONObject;

/** Controls the host's universal low-latency ink path.
 *
 * The socket never captures or reinjects Android input. rm-inkd observes the
 * marker read-only in parallel, so the foreground app receives the original
 * MotionEvents and remains the sole owner of the saved stroke. The host layer
 * is only a short-lived visual prediction while that real draw catches up.
 */
final class HostInkController {
    private static final String TAG = "EinkCenter";
    private static final String SOCKET = "/dev/remarkable/ink-control.sock";
    private static final String OWNER = "eink-center";
    static final int LEASE_MS = 15_000;
    private static final AtomicLong NEXT_ID = new AtomicLong(1);

    private HostInkController() {}

    static boolean enable(Rect bounds, int brushWidth) {
        if (bounds == null || bounds.isEmpty()) return false;
        try {
            final JSONObject params = new JSONObject();
            params.put("x", bounds.left);
            params.put("y", bounds.top);
            params.put("width", bounds.width());
            params.put("height", bounds.height());
            params.put("brushWidth", Math.max(1, Math.min(32, brushWidth)));
            params.put("rgba", 0xff000000L);
            params.put("commitMode", 2); // spatial app-frame reconciliation
            params.put("owner", OWNER);
            params.put("leaseMs", LEASE_MS);
            return call("ink.enable", params) != null;
        } catch (Exception error) {
            Log.w(TAG, "could not enable universal fast ink", error);
            return false;
        }
    }

    static boolean renew() {
        try {
            final JSONObject params = new JSONObject();
            params.put("owner", OWNER);
            params.put("leaseMs", LEASE_MS);
            return call("ink.renew", params) != null;
        } catch (Exception error) {
            return false;
        }
    }

    static boolean disable() {
        try {
            final JSONObject params = new JSONObject();
            params.put("owner", OWNER);
            return call("ink.disable", params) != null;
        } catch (Exception error) {
            return false;
        }
    }

    /** Toggle raw-contact full-panel refresh. rm-inkd owns this switch so it
     *  can make it mutually exclusive with every predictive-write owner. */
    static boolean setPenRefresh(boolean enabled) {
        try {
            final JSONObject params = new JSONObject();
            params.put("enabled", enabled ? 1 : 0);
            return call("ink.penRefresh", params) != null;
        } catch (Exception error) {
            Log.w(TAG, "could not set pen refresh mode", error);
            return false;
        }
    }

    /** Null means the host broker could not be reached. */
    static Boolean penRefreshEnabled() {
        final JSONObject result = call("ink.status", null);
        return result == null ? null : result.optBoolean("penRefresh", false);
    }

    private static JSONObject call(String method, JSONObject params) {
        try {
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
                if (line == null) return null;
                final JSONObject response = new JSONObject(line);
                if (response.has("error")) {
                    Log.w(TAG, method + " refused: " + response.opt("error"));
                    return null;
                }
                return response.optJSONObject("result");
            }
        } catch (Exception error) {
            Log.w(TAG, "host " + method + " failed: " + error.getMessage());
            return null;
        }
    }
}
