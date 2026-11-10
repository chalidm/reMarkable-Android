// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.graphics.Typeface;
import android.util.AttributeSet;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;

/**
 * A row of equal segments, one of which is the chosen value.
 *
 * This replaces the sliders for every setting that only ever takes one of a
 * handful of values. Dragging a 40 dp thumb across a 1073 dp track emits a
 * partial panel update per frame and re-lays-out the value label with each
 * one; a segment is one tap, one bounded update, and the choice is readable
 * without moving anything. State is carried by fill and weight, never tone:
 * the chosen segment is solid ink, and an unavailable control thins its
 * border to a hairline and fills nothing while its labels stay full ink.
 */
public final class SegmentedControl extends LinearLayout {
    interface OnValueChanged {
        void onValueChanged(int value);
    }

    private final List<TextView> cells = new ArrayList<>();
    private final List<View> dividers = new ArrayList<>();
    private int[] values = new int[0];
    private int selected = -1;
    private OnValueChanged listener;
    private TextView notice;
    private CharSequence unavailableReason;

    public SegmentedControl(Context context) {
        this(context, null);
    }

    public SegmentedControl(Context context, AttributeSet attributes) {
        super(context, attributes);
        setOrientation(HORIZONTAL);
        setBackgroundResource(R.drawable.segment_container);
        setClipToOutline(true);
    }

    void setOptions(CharSequence[] labels, int[] optionValues) {
        if (labels.length != optionValues.length)
            throw new IllegalArgumentException("labels and values differ in length");
        removeAllViews();
        cells.clear();
        dividers.clear();
        notice = null;
        values = optionValues.clone();
        final boolean enabled = isEnabled();
        for (int index = 0; index < labels.length; ++index) {
            if (index > 0) {
                final View divider = new View(getContext());
                divider.setBackgroundResource(R.drawable.segment_divider);
                divider.setEnabled(enabled);
                addView(divider, new LayoutParams(
                        dp(enabled ? 2 : 1), LayoutParams.MATCH_PARENT));
                dividers.add(divider);
            }
            final TextView cell = new TextView(getContext());
            cell.setText(labels[index]);
            cell.setGravity(Gravity.CENTER);
            cell.setTextColor(getContext().getColorStateList(R.color.on_activated));
            cell.setTextSize(16);
            cell.setSingleLine(true);
            cell.setIncludeFontPadding(false);
            cell.setBackgroundResource(R.drawable.segment_item);
            cell.setEnabled(enabled);
            final int chosen = index;
            cell.setOnClickListener(view -> choose(chosen));
            addView(cell, new LayoutParams(0, LayoutParams.MATCH_PARENT, 1f));
            cells.add(cell);
        }
        if (selected >= values.length) selected = -1;
        render();
        applyUnavailable();
    }

    /** A control the current situation never reads is not offered at all: its
     * cells give way to a dashed box stating the reason, which cannot be
     * misread as a live control the way a thinner border could. Pass null to
     * offer the cells again. */
    void setUnavailable(CharSequence reason) {
        unavailableReason = reason;
        applyUnavailable();
    }

    private void applyUnavailable() {
        final boolean unavailable = unavailableReason != null;
        for (TextView cell : cells) cell.setVisibility(unavailable ? GONE : VISIBLE);
        for (View divider : dividers) divider.setVisibility(unavailable ? GONE : VISIBLE);
        if (unavailable) {
            if (notice == null) {
                notice = new TextView(getContext());
                notice.setGravity(Gravity.CENTER);
                notice.setTextColor(0xff000000);
                notice.setTextSize(14);
                notice.setSingleLine(true);
                notice.setEllipsize(android.text.TextUtils.TruncateAt.END);
                notice.setPadding(dp(12), 0, dp(12), 0);
                addView(notice, new LayoutParams(0, LayoutParams.MATCH_PARENT, 1f));
            }
            notice.setText(unavailableReason);
            notice.setVisibility(VISIBLE);
            setBackgroundResource(R.drawable.control_unavailable);
        } else {
            if (notice != null) notice.setVisibility(GONE);
            setBackgroundResource(R.drawable.segment_container);
        }
        jumpDrawablesToCurrentState();
    }

    /** Selects the exact value, or the nearest option when a stored value
     * lies outside the set (older profiles carry free-form slider values).
     * Showing the nearest option never rewrites the store; only a tap does. */
    void setValue(int value) {
        int best = -1;
        long bestDistance = Long.MAX_VALUE;
        for (int index = 0; index < values.length; ++index) {
            final long distance = Math.abs((long) values[index] - value);
            if (distance < bestDistance) {
                best = index;
                bestDistance = distance;
            }
        }
        selected = best;
        render();
    }

    int getValue() {
        return selected < 0 ? 0 : values[selected];
    }

    void setOnValueChanged(OnValueChanged value) {
        listener = value;
    }

    @Override public void setEnabled(boolean enabled) {
        super.setEnabled(enabled);
        for (TextView cell : cells) cell.setEnabled(enabled);
        for (View divider : dividers) {
            divider.setEnabled(enabled);
            final ViewGroup.LayoutParams params = divider.getLayoutParams();
            if (params != null) {
                params.width = dp(enabled ? 2 : 1);
                divider.setLayoutParams(params);
            }
        }
        jumpDrawablesToCurrentState();
    }

    private void choose(int index) {
        if (!isEnabled() || unavailableReason != null || index == selected) return;
        selected = index;
        render();
        if (listener != null) listener.onValueChanged(values[index]);
    }

    private void render() {
        for (int index = 0; index < cells.size(); ++index) {
            final TextView cell = cells.get(index);
            final boolean active = index == selected;
            cell.setActivated(active);
            cell.setTypeface(active ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            cell.jumpDrawablesToCurrentState();
        }
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
