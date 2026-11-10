// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.graphics.drawable.Drawable;
import android.view.View;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.TextView;

/**
 * The detail pane: the complete profile of one app, or of the default every
 * app starts from. Every control writes through {@link Listener} as it is
 * changed - there is no OK/Cancel, and no dialog stacked on a dialog. While
 * E-Ink Center is in front the edited app is not, so nothing here repaints
 * the panel beyond the control itself. */
final class ProfilePane {
    interface Listener {
        void onProfileChanged(DisplayProfile profile);
        void onAdjustColor();
        void onRevert();
    }

    private final Context context;
    private final Listener listener;
    private final ImageView icon;
    private final TextView name;
    private final TextView packageName;
    private final TextView scope;
    private final TextView note;
    private final TextView colorSummary;
    private final ModeCards modes;
    private final RefreshControls refresh;
    private final SegmentedControl fastInk;
    private final SegmentedControl palm;
    private final SegmentedControl flatten;
    private final Button revert;
    private DisplayProfile profile = new DisplayProfile();
    private boolean binding;

    ProfilePane(View root, Listener listener) {
        this.context = root.getContext();
        this.listener = listener;
        icon = root.findViewById(R.id.detail_icon);
        name = root.findViewById(R.id.detail_name);
        packageName = root.findViewById(R.id.detail_package);
        scope = root.findViewById(R.id.detail_scope);
        note = root.findViewById(R.id.detail_note);
        colorSummary = root.findViewById(R.id.color_summary);
        revert = root.findViewById(R.id.detail_revert);

        modes = new ModeCards(root.findViewById(R.id.waveform_cards), 122, 16, 19f, 14f,
                mode -> {
                    profile.mode = mode;
                    commit();
                });
        refresh = new RefreshControls(root);
        refresh.setListener(changed -> commit());

        final CharSequence off = context.getString(R.string.off);
        final CharSequence on = context.getString(R.string.on);
        fastInk = root.findViewById(R.id.pen_fast_ink);
        fastInk.setOptions(new CharSequence[] {
                off,
                context.getString(R.string.pen_fast_ink_thin),
                context.getString(R.string.pen_fast_ink_medium),
                context.getString(R.string.pen_fast_ink_bold)},
                new int[] {0, 2, 4, 7});
        fastInk.setOnValueChanged(value -> {
            profile.fastInkWidth = value;
            commit();
        });
        palm = root.findViewById(R.id.pen_palm);
        palm.setOptions(new CharSequence[] {off, on}, new int[] {0, 1});
        palm.setOnValueChanged(value -> {
            profile.palmRejection = value != 0;
            commit();
        });
        flatten = root.findViewById(R.id.pen_flatten);
        flatten.setOptions(new CharSequence[] {off, on}, new int[] {0, 1});
        flatten.setOnValueChanged(value -> {
            profile.monoFlatten = value != 0;
            commit();
        });

        root.findViewById(R.id.color_adjust).setOnClickListener(
                view -> listener.onAdjustColor());
        root.findViewById(R.id.preset_reader).setOnClickListener(view -> {
            profile = DisplayProfile.reader();
            render();
            commit();
        });
        root.findViewById(R.id.preset_balanced).setOnClickListener(view -> {
            profile = DisplayProfile.balanced();
            render();
            commit();
        });
        revert.setOnClickListener(view -> listener.onRevert());
    }

    /** @param packageName null for the default row. */
    void bind(CharSequence label, String packageName, Drawable appIcon,
            DisplayProfile value, boolean explicit, ColorProfile color,
            boolean colorExplicit) {
        binding = true;
        final boolean isDefault = packageName == null;
        name.setText(label);
        this.packageName.setText(isDefault
                ? context.getString(R.string.default_package_caption) : packageName);
        if (appIcon != null) icon.setImageDrawable(appIcon);
        else icon.setImageResource(R.drawable.ic_eink_center);
        scope.setActivated(!isDefault && explicit);
        scope.setText(isDefault ? R.string.scope_default
                : explicit ? R.string.scope_this_app : R.string.scope_follows_default);
        scope.jumpDrawablesToCurrentState();
        profile = value.copy().sanitize();
        render();
        colorSummary.setText(color.isNeutral()
                ? R.string.color_summary_neutral : R.string.color_summary_custom);
        note.setText(isDefault ? context.getString(R.string.note_default)
                : context.getString(R.string.note_app_fmt, label));
        revert.setEnabled(!isDefault && (explicit || colorExplicit));
        binding = false;
    }

    private void render() {
        modes.setSelected(profile.mode);
        refresh.bind(profile);
        fastInk.setValue(profile.fastInkWidth);
        palm.setValue(profile.palmRejection ? 1 : 0);
        flatten.setValue(profile.monoFlatten ? 1 : 0);
        // A monochrome waveform already flattens pixels in the host's scoped
        // copy path; the per-app flatten only means something in colour.
        flatten.setUnavailable(DisplayModeService.isMonochrome(profile.mode)
                ? context.getString(R.string.not_used_in_mode_fmt, profile.mode.label) : null);
    }

    private void commit() {
        if (binding) return;
        profile.sanitize();
        listener.onProfileChanged(profile.copy());
    }
}
