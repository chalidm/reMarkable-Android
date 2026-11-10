// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.metrics;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicLong;

import org.json.JSONObject;

/** Bounded client for the existing rm-androidd control socket. */
final class HostControl {
    private static final String TAG = "EinkMetrics";
    private static final String CONTROL = "/dev/remarkable/control.sock";
    private static final AtomicLong NEXT_ID = new AtomicLong(1L);

    private HostControl() {}

    static JSONObject getMetrics() {
        final JSONObject request = new JSONObject();
        try {
            request.put("jsonrpc", "2.0");
            request.put("id", NEXT_ID.getAndIncrement());
            request.put("method", "display.getMetrics");
            request.put("params", new JSONObject());
        } catch (Exception error) {
            return null;
        }
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(
                    CONTROL, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(1_500);
            final OutputStream output = socket.getOutputStream();
            output.write((request.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            output.flush();
            final BufferedReader reader = new BufferedReader(new InputStreamReader(
                    socket.getInputStream(), StandardCharsets.UTF_8));
            final String line = reader.readLine();
            if (line == null || line.length() > 128 * 1024) return null;
            final JSONObject response = new JSONObject(line);
            if (response.has("error")) {
                Log.w(TAG, "display.getMetrics rejected: " + response.opt("error"));
                return null;
            }
            return response.optJSONObject("result");
        } catch (Exception error) {
            Log.w(TAG, "display.getMetrics failed: " + error.getMessage());
            return null;
        }
    }
}
