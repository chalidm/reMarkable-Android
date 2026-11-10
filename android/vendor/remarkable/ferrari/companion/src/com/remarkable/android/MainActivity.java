// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.android;

import android.app.Activity;
import android.os.Bundle;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import org.json.JSONObject;

public final class MainActivity extends Activity {
    private static final String CONTROL = "/dev/remarkable/control.sock";
    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private TextView status;
    private Button xoviButton;
    private EditText ssid;
    private EditText passphrase;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        showControls();
    }

    private Button button(String label, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(listener);
        return button;
    }

    private void showControls() {
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int padding = 32;
        layout.setPadding(padding, padding, padding, padding);
        status = new TextView(this);
        status.setTextSize(20f);
        layout.addView(status);
        layout.addView(button("Battery status", view -> rpc("battery.get")));
        layout.addView(button("Wi-Fi status", view -> rpc("wifi.status")));
        layout.addView(button("Scan Wi-Fi", view -> rpc("wifi.scan")));
        ssid = new EditText(this);
        ssid.setHint("Wi-Fi name (SSID)");
        layout.addView(ssid);
        passphrase = new EditText(this);
        passphrase.setHint("Wi-Fi passphrase");
        passphrase.setInputType(android.text.InputType.TYPE_CLASS_TEXT |
                android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
        layout.addView(passphrase);
        layout.addView(button("Connect Wi-Fi", view -> connectWifi()));
        layout.addView(button("Full e-ink refresh", view -> rpc("eink.fullRefresh")));

        // XOVI is never allowed to launch itself on the Android host. This
        // preference asks the host session broker to preload it into the one
        // xochitl process the broker starts after Android releases the panel.
        xoviButton = button("reMarkable extensions: …", view -> toggleXovi());
        layout.addView(xoviButton);
        refreshXovi();

        layout.addView(button("Low-latency ink canvas", view -> setContentView(new InkCanvas(this))));
        layout.addView(button("Suspend", view -> rpc("power.suspend")));
        setContentView(layout);
    }

    private void rpc(String method) {
        rpc(method, new JSONObject());
    }

    private void connectWifi() {
        JSONObject params = new JSONObject();
        try {
            params.put("ssid", ssid.getText().toString());
            params.put("passphrase", passphrase.getText().toString());
        } catch (Exception error) {
            status.setText(error.getMessage());
            return;
        }
        rpc("wifi.connect", params);
    }

    private void rpc(String method, JSONObject params) {
        status.setText("Working…");
        executor.execute(() -> {
            try {
                JSONObject result = HostRpc.call(CONTROL, method, params);
                runOnUiThread(() -> status.setText(result.toString()));
            } catch (Exception error) {
                runOnUiThread(() -> status.setText(error.getMessage()));
            }
        });
    }

    @Override public void onBackPressed() { showControls(); }
    @Override protected void onDestroy() { executor.shutdownNow(); super.onDestroy(); }

    private void showXovi(boolean enabled, boolean available, String lastResult) {
        String label = enabled ? "reMarkable extensions: On"
                               : "reMarkable extensions: Off";
        if (enabled && !available) label += " (XOVI not installed)";
        else if (enabled && "fallback".equals(lastResult)) label += " (plain UI fallback)";
        else if (enabled && "error".equals(lastResult)) label += " (safety check failed)";
        xoviButton.setText(label);
    }

    private void refreshXovi() {
        executor.execute(() -> {
            try {
                JSONObject result = HostRpc.call(CONTROL, "session.getXovi", new JSONObject());
                boolean enabled = result.optBoolean("enabled", false);
                boolean available = result.optBoolean("available", false);
                String lastResult = result.optString("lastResult", "unknown");
                runOnUiThread(() -> showXovi(enabled, available, lastResult));
            } catch (Exception error) {
                runOnUiThread(() -> xoviButton.setText("reMarkable extensions: unavailable"));
            }
        });
    }

    private void toggleXovi() {
        xoviButton.setText("reMarkable extensions: …");
        executor.execute(() -> {
            try {
                JSONObject current = HostRpc.call(CONTROL, "session.getXovi", new JSONObject());
                boolean next = !current.optBoolean("enabled", false);
                JSONObject parameters = new JSONObject();
                parameters.put("enabled", next ? 1 : 0);
                HostRpc.call(CONTROL, "session.setXovi", parameters);
                JSONObject applied = HostRpc.call(CONTROL, "session.getXovi", new JSONObject());
                boolean enabled = applied.optBoolean("enabled", next);
                boolean available = applied.optBoolean("available", false);
                String lastResult = applied.optString("lastResult", "unknown");
                runOnUiThread(() -> {
                    showXovi(enabled, available, lastResult);
                    if (!enabled) {
                        status.setText("XOVI stays off in reMarkable UI sessions.");
                    } else if (!available) {
                        status.setText("XOVI is enabled but not installed; switches use the plain UI.");
                    } else {
                        status.setText("XOVI will load on the next switch to the reMarkable UI.");
                    }
                });
            } catch (Exception error) {
                runOnUiThread(() -> {
                    status.setText(String.valueOf(error.getMessage()));
                    refreshXovi();
                });
            }
        });
    }
}
