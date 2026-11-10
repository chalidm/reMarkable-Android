// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.graphics.Color;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Shared high-contrast editor used by both the task-less quick overlay and
 * the full E-Ink Center. It emits immutable snapshots while the thumb moves
 * and a final event on release/reset. */
final class ColorProfileEditor extends LinearLayout {
    interface Listener {
        void onChanged(ColorProfile profile, boolean finalChange);
    }

    private static final class Binding {
        final String key;
        final String title;
        final int minimum;
        final int neutral;
        final boolean colorOnly;
        final TextView label;
        final SeekBar bar;
        final Button reset;

        Binding(String key, String title, int minimum, int neutral, boolean colorOnly,
                TextView label, SeekBar bar, Button reset) {
            this.key = key;
            this.title = title;
            this.minimum = minimum;
            this.neutral = neutral;
            this.colorOnly = colorOnly;
            this.label = label;
            this.bar = bar;
            this.reset = reset;
        }
    }

    private final ColorProfile profile;
    private final Listener listener;
    private final List<Binding> bindings = new ArrayList<>();
    private final TextView monochromeNote;
    private final Button reset;
    private boolean editorEnabled = true;
    private boolean monochrome;
    private String modeLabel = "";

    ColorProfileEditor(Context context, ColorProfile initial, DisplayMode mode,
            Listener listener) {
        super(context);
        this.profile = initial.copy().sanitize();
        this.listener = listener;
        setOrientation(VERTICAL);

        final TextView explanation = text(context,
                "Tune the image sent to the panel. Changes are saved for this app and previewed live.",
                15, false);
        explanation.setPadding(0, dp(4), 0, dp(8));
        addView(explanation, matchWrap());

        // Keep reset above the long slider list. The quick overlay only shows
        // part of the editor at once, so a footer action was technically
        // present but easy to miss and slow to reach on e-ink.
        reset = new Button(context);
        reset.setText(R.string.color_reset);
        reset.setTextColor(Color.BLACK);
        reset.setTextSize(15);
        reset.setTypeface(reset.getTypeface(), android.graphics.Typeface.BOLD);
        reset.setAllCaps(true);
        reset.setBackgroundResource(R.drawable.eink_button);
        reset.setStateListAnimator(null);
        final LayoutParams resetParams = new LayoutParams(
                LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT);
        resetParams.topMargin = dp(4);
        resetParams.bottomMargin = dp(12);
        reset.setMinHeight(dp(56));
        addView(reset, resetParams);
        reset.setOnClickListener(view -> {
            copyInto(new ColorProfile(), profile);
            refreshBars();
            updateResetState();
            if (listener != null) listener.onChanged(profile.copy(), true);
        });

        monochromeNote = text(context,
                "This mode is monochrome. Colour, hue and channel controls are saved but inactive; image brightness, contrast and gamma still apply.",
                14, true);
        monochromeNote.setPadding(dp(12), dp(8), dp(12), dp(8));
        addView(monochromeNote, matchWrap());

        addSlider("brightness", "Image brightness", -50, 50, false);
        addSlider("contrast", "Contrast", 50, 150, false);
        addSlider("gamma", "Gamma", 50, 200, false);
        addSlider("saturation", "Colour saturation", 0, 200, true);
        addSlider("hue", "Hue", -180, 180, true);
        addSlider("temperature", "Temperature (cool / warm)", -100, 100, true);
        addSlider("tint", "Tint (green / magenta)", -100, 100, true);
        addSlider("red", "Red level", 50, 150, true);
        addSlider("green", "Green level", 50, 150, true);
        addSlider("blue", "Blue level", 50, 150, true);
        setMode(mode);
    }

    ColorProfile value() { return profile.copy(); }

    void setMode(DisplayMode mode) {
        monochrome = mode == DisplayMode.MONO_FAST || mode == DisplayMode.MONO_QUALITY;
        modeLabel = mode.label;
        monochromeNote.setVisibility(monochrome ? View.VISIBLE : View.GONE);
        updateEnabledState();
    }

    void setEditorEnabled(boolean enabled) {
        editorEnabled = enabled;
        updateEnabledState();
    }

    private void addSlider(String key, String title, int minimum, int maximum,
            boolean colorOnly) {
        final LinearLayout heading = new LinearLayout(getContext());
        heading.setOrientation(HORIZONTAL);
        heading.setGravity(Gravity.CENTER_VERTICAL);
        final LayoutParams headingParams = matchWrap();
        headingParams.topMargin = dp(8);
        addView(heading, headingParams);

        final TextView label = text(getContext(), "", 15, true);
        final LayoutParams labelParams = new LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f);
        heading.addView(label, labelParams);

        final Button resetButton = new Button(getContext());
        resetButton.setText(R.string.color_slider_reset);
        resetButton.setContentDescription(getContext().getString(
                R.string.color_slider_reset_description, title));
        resetButton.setTextColor(Color.BLACK);
        resetButton.setTextSize(14);
        resetButton.setTypeface(resetButton.getTypeface(), android.graphics.Typeface.BOLD);
        resetButton.setAllCaps(true);
        resetButton.setBackgroundResource(R.drawable.eink_button);
        resetButton.setStateListAnimator(null);
        resetButton.setMinWidth(dp(96));
        resetButton.setMinHeight(dp(48));
        final LayoutParams resetParams = new LayoutParams(dp(96), dp(48));
        resetParams.leftMargin = dp(12);
        heading.addView(resetButton, resetParams);

        final SeekBar bar = new EinkSlider(getContext());
        bar.setMax(maximum - minimum);
        bar.setProgress(profile.get(key) - minimum);
        addView(bar, new LayoutParams(LayoutParams.MATCH_PARENT, dp(56)));

        final Binding binding = new Binding(key, title, minimum,
                new ColorProfile().get(key), colorOnly, label, bar, resetButton);
        bindings.add(binding);
        updateLabel(binding, title);
        resetButton.setOnClickListener(view -> {
            profile.set(binding.key, binding.neutral);
            binding.bar.setProgress(binding.neutral - binding.minimum);
            updateLabel(binding, binding.title);
            updateResetState();
            if (listener != null) listener.onChanged(profile.copy(), true);
        });
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress,
                    boolean fromUser) {
                if (!fromUser) return;
                profile.set(key, minimum + progress);
                updateLabel(binding, title);
                updateResetState();
                if (listener != null) listener.onChanged(profile.copy(), false);
            }

            @Override public void onStartTrackingTouch(SeekBar seekBar) {}

            @Override public void onStopTrackingTouch(SeekBar seekBar) {
                if (listener != null) listener.onChanged(profile.copy(), true);
            }
        });
    }

    private void refreshBars() {
        for (Binding binding : bindings) {
            binding.bar.setProgress(profile.get(binding.key) - binding.minimum);
            updateLabel(binding, binding.title);
        }
    }

    private void updateEnabledState() {
        for (Binding binding : bindings) {
            final boolean unavailable = monochrome && binding.colorOnly;
            final boolean enabled = editorEnabled && !unavailable;
            binding.bar.setEnabled(enabled);
            binding.label.setEnabled(enabled);
            if (binding.bar instanceof EinkSlider) {
                ((EinkSlider) binding.bar).setUnavailable(unavailable
                        ? getContext().getString(R.string.not_used_in_mode_fmt, modeLabel)
                        : null);
            }
        }
        updateResetState();
    }

    private void updateResetState() {
        final boolean enabled = editorEnabled && !profile.isNeutral();
        reset.setEnabled(enabled);
        for (Binding binding : bindings) {
            final boolean controlEnabled = editorEnabled
                    && !(monochrome && binding.colorOnly);
            final boolean resetEnabled = controlEnabled
                    && profile.get(binding.key) != binding.neutral;
            binding.reset.setEnabled(resetEnabled);
        }
    }

    private void updateLabel(Binding binding, String title) {
        final int value = profile.get(binding.key);
        final String formatted;
        if ("gamma".equals(binding.key)) {
            formatted = String.format(Locale.US, "%.2f", value / 100f);
        } else if ("hue".equals(binding.key)) {
            formatted = value + "°";
        } else if ("brightness".equals(binding.key)
                || "temperature".equals(binding.key) || "tint".equals(binding.key)) {
            formatted = (value > 0 ? "+" : "") + value;
        } else {
            formatted = value + "%";
        }
        binding.label.setText(title + ": " + formatted);
    }

    private static void copyInto(ColorProfile source, ColorProfile destination) {
        destination.brightness = source.brightness;
        destination.contrast = source.contrast;
        destination.gamma = source.gamma;
        destination.saturation = source.saturation;
        destination.hue = source.hue;
        destination.temperature = source.temperature;
        destination.tint = source.tint;
        destination.red = source.red;
        destination.green = source.green;
        destination.blue = source.blue;
    }

    private TextView text(Context context, String value, int size, boolean bold) {
        final TextView view = new TextView(context);
        view.setText(value);
        view.setTextColor(Color.BLACK);
        view.setTextSize(size);
        if (bold) view.setTypeface(view.getTypeface(), android.graphics.Typeface.BOLD);
        return view;
    }

    private LayoutParams matchWrap() {
        return new LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
