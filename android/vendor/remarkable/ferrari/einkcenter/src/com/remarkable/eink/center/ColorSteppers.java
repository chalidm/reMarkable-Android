// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.content.Context;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.Button;
import android.widget.GridLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * The quick-mode sheet's colour tab: ten channels as steppers. Each press is
 * exactly one small change previewed on the app behind the sheet; fine
 * control with sliders lives in E-Ink Center, where the edited app is not on
 * screen and a drag costs nothing. */
final class ColorSteppers {
    interface Listener {
        void onChanged(ColorProfile profile);
    }

    private static final class Channel {
        final String key;
        final int label;
        final int minimum;
        final int maximum;
        final int step;
        final boolean colorOnly;

        Channel(String key, int label, int minimum, int maximum, int step, boolean colorOnly) {
            this.key = key;
            this.label = label;
            this.minimum = minimum;
            this.maximum = maximum;
            this.step = step;
            this.colorOnly = colorOnly;
        }
    }

    private static final Channel[] GENERAL = {
        new Channel("brightness", R.string.color_brightness, -50, 50, 5, false),
        new Channel("contrast", R.string.color_contrast, 50, 150, 5, false),
        new Channel("gamma", R.string.color_gamma, 50, 200, 10, false),
    };
    private static final Channel[] COLOR_ONLY = {
        new Channel("saturation", R.string.color_saturation, 0, 200, 10, true),
        new Channel("hue", R.string.color_hue, -180, 180, 15, true),
        new Channel("temperature", R.string.color_temperature, -100, 100, 10, true),
        new Channel("tint", R.string.color_tint, -100, 100, 10, true),
        new Channel("red", R.string.color_red, 50, 150, 5, true),
        new Channel("green", R.string.color_green, 50, 150, 5, true),
        new Channel("blue", R.string.color_blue, 50, 150, 5, true),
    };

    private static final class Binding {
        final Channel channel;
        final View stepper;
        final TextView value;

        Binding(Channel channel, View stepper, TextView value) {
            this.channel = channel;
            this.stepper = stepper;
            this.value = value;
        }
    }

    private final Context context;
    private final Listener listener;
    private final List<Binding> bindings = new ArrayList<>();
    private final TextView colorOnlyLabel;
    private final Button resetAll;
    private ColorProfile profile;
    private boolean monochrome;
    private boolean enabled = true;

    ColorSteppers(View root, ColorProfile initial, DisplayMode mode, Listener listener) {
        this.context = root.getContext();
        this.listener = listener;
        this.profile = initial.copy().sanitize();
        colorOnlyLabel = root.findViewById(R.id.color_only_label);
        resetAll = root.findViewById(R.id.color_reset_all);

        final LinearLayout general = root.findViewById(R.id.color_general);
        general.removeAllViews();
        final boolean stackedGeneral = general.getOrientation() == LinearLayout.VERTICAL;
        for (int index = 0; index < GENERAL.length; ++index) {
            final View cell = cell(GENERAL[index]);
            final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    stackedGeneral ? LinearLayout.LayoutParams.MATCH_PARENT : 0,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    stackedGeneral ? 0f : 1f);
            if (index > 0) {
                if (stackedGeneral) params.topMargin = dp(12);
                else params.setMarginStart(dp(16));
            }
            general.addView(cell, params);
        }
        final GridLayout grid = root.findViewById(R.id.color_only);
        grid.removeAllViews();
        final int columns = Math.max(1, grid.getColumnCount());
        for (int index = 0; index < COLOR_ONLY.length; ++index) {
            grid.addView(cell(COLOR_ONLY[index]),
                    gridLayout(index, COLOR_ONLY.length, columns));
        }
        resetAll.setOnClickListener(view -> {
            profile = new ColorProfile();
            render();
            listener.onChanged(profile.copy());
        });
        setMode(mode);
        render();
    }

    void setProfile(ColorProfile value) {
        profile = value.copy().sanitize();
        render();
    }

    void setMode(DisplayMode mode) {
        monochrome = mode == DisplayMode.MONO_FAST || mode == DisplayMode.MONO_QUALITY;
        colorOnlyLabel.setText(monochrome
                ? context.getString(R.string.color_only_section_mono_fmt, mode.label)
                : context.getString(R.string.color_only_section_color));
        updateEnabledState();
    }

    void setEnabled(boolean value) {
        enabled = value;
        updateEnabledState();
    }

    private View cell(Channel channel) {
        final LinearLayout cell = new LinearLayout(context);
        cell.setOrientation(LinearLayout.HORIZONTAL);
        cell.setGravity(Gravity.CENTER_VERTICAL);
        final TextView label = new TextView(context);
        label.setText(channel.label);
        label.setTextColor(0xff000000);
        label.setTextSize(16);
        label.setSingleLine(true);
        cell.addView(label, new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        final View stepper = LayoutInflater.from(context).inflate(R.layout.stepper, cell, false);
        final LinearLayout.LayoutParams stepperParams =
                (LinearLayout.LayoutParams) stepper.getLayoutParams();
        stepperParams.setMarginStart(dp(12));
        cell.addView(stepper, stepperParams);
        final TextView value = stepper.findViewById(R.id.stepper_value);
        final Binding binding = new Binding(channel, stepper, value);
        bindings.add(binding);
        stepper.findViewById(R.id.stepper_minus).setOnClickListener(
                view -> nudge(binding, -channel.step));
        stepper.findViewById(R.id.stepper_plus).setOnClickListener(
                view -> nudge(binding, channel.step));
        return cell;
    }

    private void nudge(Binding binding, int delta) {
        final Channel channel = binding.channel;
        final int current = profile.get(channel.key);
        final int next = Math.max(channel.minimum, Math.min(channel.maximum, current + delta));
        if (next == current) return;
        profile.set(channel.key, next);
        show(binding);
        updateResetState();
        listener.onChanged(profile.copy());
    }

    private void render() {
        for (Binding binding : bindings) show(binding);
        updateResetState();
    }

    private void show(Binding binding) {
        final int value = profile.get(binding.channel.key);
        final String formatted;
        switch (binding.channel.key) {
            case "gamma":
                formatted = String.format(Locale.US, "%.2f", value / 100f);
                break;
            case "hue":
                formatted = value + "°";
                break;
            case "brightness":
            case "temperature":
            case "tint":
                formatted = (value > 0 ? "+" : "") + value;
                break;
            default:
                formatted = value + "%";
                break;
        }
        binding.value.setText(formatted);
    }

    private void updateEnabledState() {
        for (Binding binding : bindings) {
            final boolean unavailable = monochrome && binding.channel.colorOnly;
            setStepperEnabled(binding.stepper, enabled && !unavailable);
            binding.stepper.findViewById(R.id.stepper_body).setVisibility(
                    unavailable ? View.GONE : View.VISIBLE);
            binding.stepper.findViewById(R.id.stepper_notice).setVisibility(
                    unavailable ? View.VISIBLE : View.GONE);
            binding.stepper.setBackgroundResource(unavailable
                    ? R.drawable.control_unavailable : R.drawable.segment_container);
        }
        updateResetState();
    }

    private void updateResetState() {
        resetAll.setEnabled(enabled && !profile.isNeutral());
    }

    private static void setStepperEnabled(View stepper, boolean enabled) {
        stepper.setEnabled(enabled);
        stepper.findViewById(R.id.stepper_minus).setEnabled(enabled);
        stepper.findViewById(R.id.stepper_plus).setEnabled(enabled);
        stepper.findViewById(R.id.stepper_divider_start).setEnabled(enabled);
        stepper.findViewById(R.id.stepper_divider_end).setEnabled(enabled);
        stepper.jumpDrawablesToCurrentState();
    }

    private GridLayout.LayoutParams gridLayout(int index, int count, int columns) {
        final int column = index % columns;
        final int row = index / columns;
        final int lastRow = (count - 1) / columns;
        final int halfGap = dp(8);
        final GridLayout.LayoutParams params = new GridLayout.LayoutParams();
        params.rowSpec = GridLayout.spec(row);
        params.columnSpec = GridLayout.spec(column, 1f);
        params.width = 0;
        params.height = GridLayout.LayoutParams.WRAP_CONTENT;
        params.setGravity(Gravity.FILL_HORIZONTAL);
        params.setMargins(column == 0 ? 0 : halfGap, 0,
                column == columns - 1 ? 0 : halfGap,
                row == lastRow ? 0 : dp(12));
        return params;
    }

    private int dp(int value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }
}
