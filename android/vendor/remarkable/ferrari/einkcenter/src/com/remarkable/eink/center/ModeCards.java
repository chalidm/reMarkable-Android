// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.GridLayout;
import android.widget.TextView;
import java.util.EnumMap;
import java.util.Map;

/** The four waveform cards, two by two. Shared by the detail pane and the
 * quick-mode sheet; only the card height and type sizes differ. */
final class ModeCards {
    interface Listener {
        void onModeChosen(DisplayMode mode);
    }

    private final Map<DisplayMode, View> cards = new EnumMap<>(DisplayMode.class);

    ModeCards(GridLayout grid, int cardHeightDp, int rowGapDp, float titleSp,
            float detailSp, Listener listener) {
        final Context context = grid.getContext();
        final LayoutInflater inflater = LayoutInflater.from(context);
        final DisplayMode[] modes = DisplayMode.values();
        grid.removeAllViews();
        for (int index = 0; index < modes.length; ++index) {
            final DisplayMode mode = modes[index];
            final View card = inflater.inflate(R.layout.mode_card, grid, false);
            final TextView title = card.findViewById(R.id.mode_title);
            final TextView detail = card.findViewById(R.id.mode_detail);
            title.setText(mode.label);
            title.setTextSize(titleSp);
            detail.setText(detailFor(mode));
            detail.setTextSize(detailSp);
            card.setOnClickListener(view -> {
                setSelected(mode);
                if (listener != null) listener.onModeChosen(mode);
            });
            grid.addView(card, layout(context, index, modes.length, cardHeightDp, rowGapDp));
            cards.put(mode, card);
        }
    }

    void setSelected(DisplayMode mode) {
        for (Map.Entry<DisplayMode, View> entry : cards.entrySet()) {
            final boolean active = entry.getKey() == mode;
            final View card = entry.getValue();
            card.setActivated(active);
            final TextView title = card.findViewById(R.id.mode_title);
            title.setTypeface(active
                    ? Typeface.create("sans-serif", Typeface.BOLD)
                    : Typeface.create("sans-serif-medium", Typeface.NORMAL));
            card.findViewById(R.id.mode_in_use).setVisibility(
                    active ? View.VISIBLE : View.INVISIBLE);
            card.jumpDrawablesToCurrentState();
        }
    }

    void setEnabled(boolean enabled) {
        for (View card : cards.values()) card.setEnabled(enabled);
    }

    static int detailFor(DisplayMode mode) {
        switch (mode) {
            case MONO_FAST: return R.string.mode_detail_mono_fast;
            case MONO_QUALITY: return R.string.mode_detail_mono_quality;
            case COLOR: return R.string.mode_detail_color;
            case COLOR_FULL_GPU_GHOST: return R.string.mode_detail_color_full_gpu_ghost;
            default: throw new AssertionError("Unhandled display mode " + mode);
        }
    }

    /** Two equal columns with a 12 dp gutter; the grid supplies the geometry. */
    private static GridLayout.LayoutParams layout(Context context, int index,
            int count, int heightDp, int rowGapDp) {
        final int column = index % 2;
        final int row = index / 2;
        final int lastRow = (count - 1) / 2;
        final float density = context.getResources().getDisplayMetrics().density;
        final int halfGap = Math.round(6f * density);
        final int rowGap = Math.round(rowGapDp * density);
        final GridLayout.LayoutParams params = new GridLayout.LayoutParams();
        params.rowSpec = GridLayout.spec(row);
        params.columnSpec = GridLayout.spec(column, 1f);
        params.width = 0;
        params.height = Math.round(heightDp * density);
        params.setGravity(Gravity.FILL);
        params.setMargins(column == 0 ? 0 : halfGap, 0,
                column == 0 ? halfGap : 0, row == lastRow ? 0 : rowGap);
        return params;
    }
}
