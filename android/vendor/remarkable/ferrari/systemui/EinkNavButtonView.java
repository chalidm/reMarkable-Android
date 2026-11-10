// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
package com.android.systemui.navigationbar.buttons;

import android.content.Context;
import android.content.Intent;
import android.util.AttributeSet;
import android.view.View;
import android.widget.ImageView;

/**
 * A navigation-bar button that drives the e-ink panel.
 *
 * Two of these sit beside back, home and recents: one refreshes the panel now,
 * one opens the waveform picker for whatever app is in front. Neither action
 * can be performed here - the host's control socket is reachable only to the
 * E-Ink Center's UID - so the button broadcasts and that package does the
 * work. The broadcast is explicit rather than implicit so it cannot be
 * intercepted, and it is sent as the current user because the navigation bar
 * runs as the system user regardless of who is looking at it.
 */
public class EinkNavButtonView extends ImageView implements View.OnClickListener {

    private static final String EINK_PACKAGE = "com.remarkable.eink.center";
    private static final String RECEIVER =
            "com.remarkable.eink.center.NavButtonReceiver";

    private String action = "";

    public EinkNavButtonView(Context context, AttributeSet attributes) {
        super(context, attributes);
        setOnClickListener(this);
    }

    /** Set from the layout that inflates this button. */
    public void setEinkAction(String einkAction) {
        action = einkAction == null ? "" : einkAction;
    }

    @Override
    public void onClick(View view) {
        if (action.isEmpty()) return;
        final Intent intent = new Intent(action);
        intent.setClassName(EINK_PACKAGE, RECEIVER);
        // FOREGROUND so the refresh is not deferred behind background work:
        // the whole point of the button is that the panel updates now.
        intent.addFlags(Intent.FLAG_RECEIVER_FOREGROUND);
        getContext().sendBroadcastAsUser(intent, android.os.UserHandle.CURRENT);
    }
}
