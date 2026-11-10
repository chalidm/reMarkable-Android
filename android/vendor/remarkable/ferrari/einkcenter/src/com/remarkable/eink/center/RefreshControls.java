// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.view.View;
import android.widget.SeekBar;
import android.widget.TextView;

/**
 * The five refresh controls of a profile: idle cleanup, page-turn cleanup,
 * tap cleanup, animation detection and the post-tap hold. Shared by the
 * detail pane and the quick-mode sheet, which use the same view ids.
 *
 * Edits mutate the bound {@link DisplayProfile} in place and report it, so
 * the owner decides where it is stored. Every segment value here is a real
 * choice; a stored value outside the set shows as its nearest option.
 *
 * The controls are honest about the waveform: only flicker-reduced colour has
 * the accumulated-damage clean that "When idle" paces, Color clean already
 * cleans every settled change so counting pages or taps for it is moot, and
 * Monochrome fast is already the waveform the animation threshold would
 * switch to. A control the selected mode ignores is unavailable and says so.
 */
final class RefreshControls {
    interface Listener {
        void onChanged(DisplayProfile profile);
    }

    static final int[] IDLE_SECONDS = {0, 30, 60, 300, 600};
    static final int[] PAGE_COUNTS = {0, 1, 2, 5, 10};
    static final int[] TAP_COUNTS = {0, 1, 2, 5, 10};
    static final int[] ANIMATION_PERCENTS = {0, 10, 25, 50, 75};
    /** The hold slider moves in 50 ms steps up to the 2000 ms profile cap. */
    static final int DELAY_STEP_MS = 50;

    private final Context context;
    private final SegmentedControl idle;
    private final SegmentedControl pages;
    private final SegmentedControl taps;
    private final SegmentedControl animation;
    private final SeekBar delay;
    private final TextView delayLabel;
    private boolean enabled = true;
    private DisplayProfile profile = new DisplayProfile();
    private boolean binding;
    private Listener listener;

    RefreshControls(View root) {
        context = root.getContext();
        idle = root.findViewById(R.id.refresh_idle);
        pages = root.findViewById(R.id.refresh_pages);
        taps = root.findViewById(R.id.refresh_taps);
        animation = root.findViewById(R.id.refresh_animation);
        delay = root.findViewById(R.id.refresh_delay);
        delayLabel = root.findViewById(R.id.refresh_delay_label);

        final CharSequence off = context.getString(R.string.off);
        idle.setOptions(new CharSequence[] {off, "30s", "1m", "5m", "10m"}, IDLE_SECONDS);
        pages.setOptions(new CharSequence[] {off, "1", "2", "5", "10"}, PAGE_COUNTS);
        taps.setOptions(new CharSequence[] {off, "1", "2", "5", "10"}, TAP_COUNTS);
        // A threshold, labelled as one: the share of the screen that has to keep
        // changing before the fast waveform takes over.
        animation.setOptions(
                new CharSequence[] {off, "\u226510%", "\u226525%", "\u226550%", "\u226575%"},
                ANIMATION_PERCENTS);

        idle.setOnValueChanged(value -> {
            profile.autoRefreshEnabled = value > 0;
            if (value > 0) profile.autoRefreshSeconds = value;
            commit();
        });
        pages.setOnValueChanged(value -> {
            profile.readerRefreshPages = value;
            commit();
        });
        taps.setOnValueChanged(value -> {
            profile.refreshAfterTaps = value;
            commit();
        });
        animation.setOnValueChanged(value -> {
            profile.animationDetectEnabled = value > 0;
            if (value > 0) profile.animationAreaPercent = value;
            commit();
        });
        delay.setMax(DisplayProfile.MAX_UPDATE_DELAY_MS / DELAY_STEP_MS);
        delay.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int value, boolean fromUser) {
                showDelay(value * DELAY_STEP_MS);
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {
                if (binding) return;
                // Apply on release only: the label repaints while the thumb
                // moves, but the panel is not driven by intermediate values.
                final int milliseconds = bar.getProgress() * DELAY_STEP_MS;
                profile.updateDelayMs = milliseconds;
                profile.updateDelayEnabled = milliseconds > 0;
                commit();
            }
        });
    }

    void setListener(Listener value) {
        listener = value;
    }

    /** Binds and thereafter mutates {@code shared} in place. */
    void bind(DisplayProfile shared) {
        binding = true;
        profile = shared;
        idle.setValue(profile.autoRefreshEnabled ? profile.autoRefreshSeconds : 0);
        pages.setValue(profile.readerRefreshPages);
        taps.setValue(profile.refreshAfterTaps);
        animation.setValue(profile.animationDetectEnabled ? profile.animationAreaPercent : 0);
        final int milliseconds = profile.updateDelayEnabled ? profile.updateDelayMs : 0;
        delay.setProgress(Math.round(milliseconds / (float) DELAY_STEP_MS));
        showDelay(milliseconds);
        applyAvailability();
        binding = false;
    }

    /** Which controls the bound waveform actually consults. */
    static boolean idleAppliesTo(DisplayMode mode) {
        return mode == DisplayMode.COLOR;
    }

    static boolean countersApplyTo(DisplayMode mode) {
        return mode != DisplayMode.COLOR_FULL_GPU_GHOST;
    }

    static boolean animationAppliesTo(DisplayMode mode) {
        return mode != DisplayMode.MONO_FAST;
    }

    private void applyAvailability() {
        final DisplayMode mode = profile.mode == null ? DisplayMode.COLOR : profile.mode;
        final CharSequence reason = context.getString(R.string.not_used_in_mode_fmt, mode.label);
        available(idle, idleAppliesTo(mode), reason);
        available(pages, countersApplyTo(mode), reason);
        available(taps, countersApplyTo(mode), reason);
        available(animation, animationAppliesTo(mode), reason);
        delay.setEnabled(enabled);
    }

    private void available(SegmentedControl control, boolean applies, CharSequence reason) {
        control.setEnabled(enabled);
        control.setUnavailable(applies ? null : reason);
    }

    DisplayProfile value() {
        return profile.copy().sanitize();
    }

    void setEnabled(boolean value) {
        enabled = value;
        applyAvailability();
    }

    private void showDelay(int milliseconds) {
        delayLabel.setText(milliseconds <= 0
                ? context.getString(R.string.off)
                : context.getString(R.string.refresh_delay_fmt, milliseconds));
    }

    private void commit() {
        if (binding || listener == null) return;
        profile.sanitize();
        listener.onChanged(profile);
    }
}
