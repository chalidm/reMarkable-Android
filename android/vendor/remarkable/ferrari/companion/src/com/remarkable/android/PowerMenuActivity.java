// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.android;

import android.app.Activity;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import org.json.JSONObject;

/**
 * Power menu, launched by the host power daemon on a long press of the
 * hardware power button. Unlike Android's stock global-actions dialog it offers
 * the rebootless switch to the stock reMarkable UI, and it routes every action
 * through the host power RPCs, matching the project's host-owned power
 * boundary. The activity is not exported: only the host's root `am start`, the
 * system and this app can open it. Monochrome, motion-free, dismissable by
 * tapping outside.
 */
public final class PowerMenuActivity extends Activity {
    private static final String CONTROL = "/dev/remarkable/control.sock";
    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private TextView status;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setFinishOnTouchOutside(true);
        getWindow().setBackgroundDrawableResource(android.R.color.white);
        WindowManager.LayoutParams params = getWindow().getAttributes();
        params.gravity = Gravity.CENTER;
        params.width = (int) (getResources().getDisplayMetrics().widthPixels * 0.8f);
        getWindow().setAttributes(params);

        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int pad = 48;
        layout.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("POWER");
        title.setTextColor(0xFF000000);
        title.setTextSize(28f);
        title.setPadding(0, 0, 0, 32);
        layout.addView(title);

        layout.addView(action("Sleep", view -> rpc("power.suspend")));
        layout.addView(action("Power off", view -> rpc("power.off")));
        // Rebootless switch: the host session broker stops this container and
        // starts stock xochitl on the same booted system. On success the
        // whole Android UI (including this dialog) goes away underneath us;
        // "Working…" is the last thing this side ever shows.
        layout.addView(action("Switch to reMarkable", view -> rpc("session.switchToStock")));
        // A plain host reboot. The release boot policy keeps Android selected,
        // so this restarts Android and loses the session; it does not select
        // the stock slot. Use the switch above to reach stock.
        layout.addView(action("Restart", view -> rpc("power.reboot")));
        layout.addView(action("Cancel", view -> finish()));

        status = new TextView(this);
        status.setTextColor(0xFF000000);
        status.setPadding(0, 24, 0, 0);
        layout.addView(status);
        setContentView(layout);
    }

    private Button action(String label, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setAllCaps(false);
        button.setText(label);
        button.setTextColor(0xFF000000);
        button.setTextSize(20f);
        button.setBackgroundColor(0xFFFFFFFF);
        button.setFilterTouchesWhenObscured(true);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        params.setMargins(0, 8, 0, 8);
        button.setLayoutParams(params);
        button.setOnClickListener(listener);
        return button;
    }

    private void rpc(String method) {
        status.setText("Working…");
        executor.execute(() -> {
            try {
                HostRpc.call(CONTROL, method, new JSONObject());
                // A successful suspend/reboot tears this activity down with
                // the framework; nothing more to do on this side.
            } catch (Exception error) {
                runOnUiThread(() -> status.setText(error.getMessage()));
            }
        });
    }

    @Override protected void onDestroy() {
        executor.shutdownNow();
        super.onDestroy();
    }
}
