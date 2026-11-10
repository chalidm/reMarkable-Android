// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

/** The waveform classes the host accepts over eink.setPolicy. */
enum DisplayMode {
    MONO_FAST("mono_fast", "Monochrome, fast"),
    MONO_QUALITY("mono_quality", "Monochrome, clean"),
    COLOR("color", "Color, flicker-reduced"),
    // The five experimental partial-waveform clean modes were retired. The
    // surviving clean mode keeps its whole-panel clean and its established
    // wire name for saved preferences.
    COLOR_FULL_GPU_GHOST("color_full_gpu_ghost", "Color, clean");

    final String wire;
    final String label;

    DisplayMode(String wire, String label) {
        this.wire = wire;
        this.label = label;
    }

    DisplayMode next() {
        final DisplayMode[] all = values();
        return all[(ordinal() + 1) % all.length];
    }

    static DisplayMode fromWire(String wire) {
        for (DisplayMode mode : values()) {
            if (mode.wire.equals(wire)) return mode;
        }
        // Existing per-app preferences for retired experimental clean modes
        // migrate to the flicker-reduced default. Match them explicitly so
        // this is deliberate rather than a side effect of unknown-value
        // handling.
        if ("color_full".equals(wire) || "color_full_multi".equals(wire)
                || "color_full_cpu".equals(wire) || "color_full_gpu".equals(wire)
                || "color_full_ghost".equals(wire)) {
            return COLOR;
        }
        // Migrate the retired automatic choice, and fail unknown future values
        // toward the new flicker-reduced default rather than a clean flash.
        return COLOR;
    }
}
