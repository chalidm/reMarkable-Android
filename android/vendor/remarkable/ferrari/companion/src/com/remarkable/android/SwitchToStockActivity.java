// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.android;

import android.app.Activity;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import org.json.JSONObject;

/**
 * Launcher entry for the rebootless reMarkable UI handoff.
 *
 * The activity deliberately has no direct system or slot control. The same
 * host broker used by the power menu validates and serializes the request;
 * if accepted, this Android process is frozen or stopped underneath it.
 *
 * The launcher entry must stay exported, so any app could start it. Starting
 * it therefore only shows a confirmation card: the request is sent solely
 * from a tap on the Switch button, and that button ignores touches while
 * another app's window covers it. After the tap it shows the session-switching
 * artwork - the same image displayd paints during the handoff - so the user
 * sees one continuous "switching" picture until the reMarkable UI is in front.
 */
public final class SwitchToStockActivity extends Activity {
    private static final String CONTROL = "/dev/remarkable/control.sock";
    /** Failsafe removal of this singleTask instance if the broker accepted
     *  the request but the quiesce never reached this activity's onStop. */
    private static final long ACCEPTED_FINISH_FAILSAFE_MS = 15_000L;
    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler handler = new Handler(Looper.getMainLooper());
    private FrameLayout root;
    private TextView status;
    private boolean requested;
    private boolean accepted;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().setBackgroundDrawableResource(android.R.color.white);
        root = new FrameLayout(this);
        root.addView(confirmationCard(), new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        setContentView(root);
    }

    private View confirmationCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setGravity(Gravity.CENTER_HORIZONTAL | Gravity.CENTER_VERTICAL);
        int padding = 64;
        card.setPadding(padding, padding, padding, padding);

        TextView title = new TextView(this);
        title.setText("Switch to reMarkable");
        title.setTextColor(0xFF000000);
        title.setTextSize(28f);
        title.setGravity(Gravity.CENTER);
        card.addView(title);

        TextView body = new TextView(this);
        body.setText("Android is paused and the reMarkable interface opens.");
        body.setTextColor(0xFF000000);
        body.setTextSize(18f);
        body.setGravity(Gravity.CENTER);
        body.setPadding(0, 24, 0, 48);
        card.addView(body);

        card.addView(button("Switch", view -> requestSwitch()));
        card.addView(button("Cancel", view -> finish()));
        return card;
    }

    private Button button(String label, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setAllCaps(false);
        button.setText(label);
        button.setTextColor(0xFF000000);
        button.setTextSize(22f);
        GradientDrawable outline = new GradientDrawable();
        outline.setColor(0xFFFFFFFF);
        outline.setStroke(3, 0xFF000000);
        button.setBackground(outline);
        // Drop touches that reach the button while another app's window is
        // drawn over it, so an overlay cannot tap on the user's behalf.
        button.setFilterTouchesWhenObscured(true);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        params.setMargins(0, 12, 0, 12);
        button.setLayoutParams(params);
        button.setOnClickListener(listener);
        return button;
    }

    private void requestSwitch() {
        if (requested) return;
        requested = true;
        showSwitchingArtwork();
        executor.execute(() -> {
            try {
                HostRpc.call(CONTROL, "session.switchToStock", new JSONObject());
                runOnUiThread(this::noteAccepted);
            } catch (Exception error) {
                runOnUiThread(() -> {
                    status.setText("Could not switch: " + String.valueOf(error.getMessage()) +
                            "\n\nTap to close.");
                    status.setVisibility(View.VISIBLE);
                    status.setOnClickListener(view -> finish());
                });
            }
        });
    }

    private void showSwitchingArtwork() {
        root.removeAllViews();

        ImageView artwork = new ImageView(this);
        artwork.setScaleType(ImageView.ScaleType.CENTER_CROP);
        artwork.setImageResource(R.drawable.session_switching);
        root.addView(artwork, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        status = new TextView(this);
        status.setGravity(Gravity.CENTER);
        int padding = 64;
        status.setPadding(padding, padding, padding, padding);
        status.setBackgroundColor(0xFFFFFFFF);
        status.setTextColor(0xFF000000);
        status.setTextSize(18f);
        status.setVisibility(View.GONE);
        root.addView(status, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
    }

    private void noteAccepted() {
        // Keep the artwork on screen through the guest quiesce instead of
        // finishing here: an immediate finish would flash the launcher for the
        // seconds until the broker blanks and freezes Android.
        accepted = true;
        handler.postDelayed(this::finish, ACCEPTED_FINISH_FAILSAFE_MS);
    }

    @Override protected void onStop() {
        // Remove this singleTask activity before (or, when the freeze wins the
        // race, right after) the warm tier freezes Android. The quiesce turns
        // the guest screen off, which lands here; a frozen delivery fires on
        // thaw instead. Either way the instance is gone before a later
        // launcher tap could merely reopen it instead of issuing another
        // request.
        if (accepted && !isFinishing()) finish();
        super.onStop();
    }

    @Override protected void onDestroy() {
        handler.removeCallbacksAndMessages(null);
        executor.shutdownNow();
        super.onDestroy();
    }
}
