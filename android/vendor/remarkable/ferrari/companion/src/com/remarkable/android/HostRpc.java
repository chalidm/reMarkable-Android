// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.android;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicLong;
import org.json.JSONObject;

final class HostRpc {
    private static final AtomicLong NEXT_ID = new AtomicLong(1);

    static JSONObject call(String socketPath, String method, JSONObject params) throws Exception {
        JSONObject request = new JSONObject();
        request.put("jsonrpc", "2.0");
        request.put("id", NEXT_ID.getAndIncrement());
        request.put("method", method);
        request.put("params", params == null ? new JSONObject() : params);
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(socketPath, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(5000);
            OutputStream output = socket.getOutputStream();
            output.write((request.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            output.flush();
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            String line = reader.readLine();
            if (line == null) throw new IllegalStateException("Host closed the control socket");
            JSONObject response = new JSONObject(line);
            if (response.has("error")) {
                throw new IllegalStateException(response.getJSONObject("error").getString("message"));
            }
            return response.getJSONObject("result");
        }
    }

    private HostRpc() {}
}
