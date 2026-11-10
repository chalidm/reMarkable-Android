// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

/** Complete foreground display policy applied by {@link DisplayModeService}.
 *
 * Storage remains field-compatible with the original ModeStore preferences:
 * old waveform, fast-ink, and palm-rejection choices are folded into this
 * value, while newer fields can still inherit independently until the user
 * saves the unified profile editor. */
final class DisplayProfile {
    static final int MIN_AUTO_REFRESH_SECONDS = 1;
    static final int MAX_AUTO_REFRESH_SECONDS = 3600;
    static final int READER_AUTO_REFRESH_SECONDS = 300;
    static final int MIN_READER_REFRESH_PAGES = 1;
    static final int MAX_READER_REFRESH_PAGES = 20;
    static final int READER_REFRESH_PAGES = 5;
    static final int MAX_UPDATE_DELAY_MS = 2000;
    static final int MAX_REFRESH_AFTER_TAPS = 100;
    static final int MIN_ANIMATION_AREA_PERCENT = 10;
    static final int MAX_ANIMATION_AREA_PERCENT = 100;

    DisplayMode mode = DisplayMode.COLOR;
    boolean autoRefreshEnabled = true;
    int autoRefreshSeconds = TuningStore.DEFAULT_AUTO_REFRESH_SECONDS;
    boolean updateDelayEnabled;
    int updateDelayMs = TuningStore.DEFAULT_DELAY_MS;
    boolean animationDetectEnabled;
    int animationAreaPercent = TuningStore.DEFAULT_AREA_PERCENT;
    /** Zero disables completed-finger-tap cleanup. */
    int refreshAfterTaps = TuningStore.DEFAULT_REFRESH_AFTER_TAPS;
    /** Zero disables page-counted reader cleanup. */
    int readerRefreshPages;
    boolean monoFlatten;
    int fastInkWidth;
    boolean palmRejection;

    DisplayProfile() {}

    DisplayProfile(DisplayProfile other) {
        mode = other.mode;
        autoRefreshEnabled = other.autoRefreshEnabled;
        autoRefreshSeconds = other.autoRefreshSeconds;
        updateDelayEnabled = other.updateDelayEnabled;
        updateDelayMs = other.updateDelayMs;
        animationDetectEnabled = other.animationDetectEnabled;
        animationAreaPercent = other.animationAreaPercent;
        refreshAfterTaps = other.refreshAfterTaps;
        readerRefreshPages = other.readerRefreshPages;
        monoFlatten = other.monoFlatten;
        fastInkWidth = other.fastInkWidth;
        palmRejection = other.palmRejection;
    }

    DisplayProfile copy() { return new DisplayProfile(this); }

    DisplayProfile sanitize() {
        if (mode == null) mode = DisplayMode.COLOR;
        autoRefreshSeconds = Math.max(MIN_AUTO_REFRESH_SECONDS,
                Math.min(MAX_AUTO_REFRESH_SECONDS, autoRefreshSeconds));
        updateDelayMs = Math.max(0, Math.min(MAX_UPDATE_DELAY_MS, updateDelayMs));
        animationAreaPercent = Math.max(MIN_ANIMATION_AREA_PERCENT,
                Math.min(MAX_ANIMATION_AREA_PERCENT, animationAreaPercent));
        refreshAfterTaps = Math.max(0,
                Math.min(MAX_REFRESH_AFTER_TAPS, refreshAfterTaps));
        readerRefreshPages = Math.max(0,
                Math.min(MAX_READER_REFRESH_PAGES, readerRefreshPages));
        if (fastInkWidth <= 0) fastInkWidth = 0;
        else if (fastInkWidth <= 3) fastInkWidth = 2;
        else if (fastInkWidth <= 5) fastInkWidth = 4;
        else fastInkWidth = 7;
        return this;
    }

    static DisplayProfile reader() {
        final DisplayProfile value = new DisplayProfile();
        value.mode = DisplayMode.MONO_QUALITY;
        value.autoRefreshEnabled = true;
        value.autoRefreshSeconds = READER_AUTO_REFRESH_SECONDS;
        value.readerRefreshPages = READER_REFRESH_PAGES;
        value.monoFlatten = true;
        value.fastInkWidth = 0;
        value.palmRejection = false;
        return value;
    }

    static DisplayProfile balanced() {
        return new DisplayProfile();
    }

    boolean isReader() { return equals(reader()); }

    @Override public boolean equals(Object other) {
        if (!(other instanceof DisplayProfile)) return false;
        final DisplayProfile value = (DisplayProfile) other;
        return mode == value.mode
                && autoRefreshEnabled == value.autoRefreshEnabled
                && autoRefreshSeconds == value.autoRefreshSeconds
                && updateDelayEnabled == value.updateDelayEnabled
                && updateDelayMs == value.updateDelayMs
                && animationDetectEnabled == value.animationDetectEnabled
                && animationAreaPercent == value.animationAreaPercent
                && refreshAfterTaps == value.refreshAfterTaps
                && readerRefreshPages == value.readerRefreshPages
                && monoFlatten == value.monoFlatten
                && fastInkWidth == value.fastInkWidth
                && palmRejection == value.palmRejection;
    }

    @Override public int hashCode() {
        int result = mode.hashCode();
        result = 31 * result + (autoRefreshEnabled ? 1 : 0);
        result = 31 * result + autoRefreshSeconds;
        result = 31 * result + (updateDelayEnabled ? 1 : 0);
        result = 31 * result + updateDelayMs;
        result = 31 * result + (animationDetectEnabled ? 1 : 0);
        result = 31 * result + animationAreaPercent;
        result = 31 * result + refreshAfterTaps;
        result = 31 * result + readerRefreshPages;
        result = 31 * result + (monoFlatten ? 1 : 0);
        result = 31 * result + fastInkWidth;
        return 31 * result + (palmRejection ? 1 : 0);
    }
}
