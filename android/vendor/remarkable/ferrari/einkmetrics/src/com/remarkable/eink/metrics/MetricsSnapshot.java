// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.metrics;

import android.os.SystemClock;

import java.util.Locale;

import org.json.JSONObject;

/** Immutable view/formatter for one displayd schema-9 metrics snapshot. */
final class MetricsSnapshot {
    private static final long PANEL_PIXELS = 1_620L * 2_160L;

    final JSONObject root;
    final long capturedMs;

    MetricsSnapshot(JSONObject root) {
        this.root = root;
        capturedMs = SystemClock.elapsedRealtime();
    }

    long value(String section, String key) {
        final JSONObject object = root.optJSONObject(section);
        return object == null ? 0L : object.optLong(key, 0L);
    }

    long nestedValue(String section, String child, String key) {
        final JSONObject object = root.optJSONObject(section);
        final JSONObject nested = object == null ? null : object.optJSONObject(child);
        return nested == null ? 0L : nested.optLong(key, 0L);
    }

    long frames() {
        return value("frames", "received");
    }

    long delta(String section, String key, MetricsSnapshot older) {
        final long now = value(section, key);
        if (older == null) return 0L;
        final long before = older.value(section, key);
        return now >= before ? now - before : now;
    }

    String dashboard(MetricsSnapshot baseline, MetricsSnapshot previous, boolean paused) {
        final MetricsSnapshot rateBase = previous == null ? baseline : previous;
        final double seconds = elapsedSeconds(rateBase);
        final long frameDelta = delta("frames", "received", rateBase);
        final long directDelta = delta("frames", "direct", rateBase);
        final long hintedDelta = delta("frames", "hintedPixels", rateBase);
        final long changedDelta = delta("frames", "damagePixels", rateBase);
        final long copiedDelta = delta("displayBackend", "copiedPixels", rateBase);

        final StringBuilder text = new StringBuilder(1_800);
        text.append(paused ? "PAUSED" : "LIVE")
                .append("   schema ").append(root.optInt("schemaVersion", 0))
                .append("   protocol ").append(root.optInt("frameProtocolVersion", 0))
                .append("/ink ").append(root.optInt("inkProtocolVersion", 0)).append('\n');
        text.append("Last sample  ").append(age()).append(" ago")
                .append("   baseline ").append(baselineAge(baseline)).append('\n');

        section(text, "FRAME FLOW");
        text.append(String.format(Locale.US,
                "Frames       %6.2f/s   total %,d   direct %5.1f%%\n",
                rate(frameDelta, seconds), frames(), percent(directDelta, frameDelta)));
        text.append(String.format(Locale.US,
                "Hinted area  %6.1f%%/frame   changed %6.1f%%/frame\n",
                pixelsPerFramePercent(hintedDelta, frameDelta),
                pixelsPerFramePercent(changedDelta, frameDelta)));
        text.append(String.format(Locale.US,
                "Copied       %6.2f MP/s   deferred %,d   stale metadata %,d\n",
                copiedDelta / 1_000_000.0 / seconds,
                value("frames", "deferred"), value("transport", "metadataDropped")));

        section(text, "PIPELINE — RECENT P50 / P95");
        timingLine(text, "Guest to host", "timingsNs", "guestToHost");
        timingLine(text, "Acquire wait", "timingsNs", "acquireWait");
        timingLine(text, "Tile differ", "timingsNs", "tileDiff");
        timingLine(text, "Backend", "timingsNs", "backend");
        timingLine(text, "Total present", "timingsNs", "total");
        timingLine(text, "Packet to ACK", "transport", "packetToAckNs");
        timingLine(text, "Post-ACK panel", "transport", "postAckNs");

        section(text, "PANEL QUEUE");
        text.append(String.format(Locale.US,
                "Executing %d   pending %d   interaction %s   failed %,d\n",
                value("panelQueue", "executing"), value("panelQueue", "pending"),
                yesNo(value("panelQueue", "interactionActive")),
                value("panelQueue", "failed")));
        text.append(String.format(Locale.US,
                "Wait last/max       %7s / %7s\n",
                duration(value("panelQueue", "lastWaitNs")),
                duration(value("panelQueue", "maximumWaitNs"))));
        text.append(String.format(Locale.US,
                "Execute last/max    %7s / %7s\n",
                duration(value("panelQueue", "lastExecutionNs")),
                duration(value("panelQueue", "maximumExecutionNs"))));
        text.append(String.format(Locale.US,
                "Queued %,d   replaced %,d   completed %,d   canceled %,d\n",
                value("panelQueue", "enqueued"), value("panelQueue", "replaced"),
                value("panelQueue", "completed"), value("panelQueue", "canceled")));

        section(text, "REFRESH / GHOST DEBT — SINCE BASELINE");
        text.append(String.format(Locale.US,
                "Automatic full +%,d   manual/other +%,d   ink-deferred +%,d\n",
                delta("refreshes", "automaticFull", baseline),
                delta("refreshes", "otherFull", baseline),
                delta("refreshes", "deferredForInk", baseline)));
        text.append(String.format(Locale.US,
                "Ghost flashes +%,d   last debt %.1f panel(s)   exact repair +%,d\n",
                delta("motion", "ghostDebtFlashes", baseline),
                value("motion", "lastGhostDebtPixels") / (double) PANEL_PIXELS,
                delta("motion", "exactRepairs", baseline)));

        section(text, "MOTION — SINCE BASELINE");
        text.append(String.format(Locale.US,
                "Active %-3s   entries +%,d   fast +%,d   skipped +%,d   exits +%,d\n",
                yesNo(value("motion", "active")), delta("motion", "entries", baseline),
                delta("motion", "fastFrames", baseline),
                delta("motion", "skipped", baseline), delta("motion", "exits", baseline)));
        text.append(String.format(Locale.US,
                "Quality settle +%,d   bounded +%,d   absorbed repair +%,d\n",
                delta("motion", "qualitySettles", baseline),
                delta("motion", "boundedSettles", baseline),
                delta("motion", "absorbedRepairs", baseline)));

        section(text, "BACKEND — SINCE BASELINE");
        text.append(String.format(Locale.US,
                "Updates +%,d   input rects +%,d   submitted +%,d\n",
                delta("displayBackend", "updates", baseline),
                delta("displayBackend", "inputRects", baseline),
                delta("displayBackend", "submittedRects", baseline)));
        text.append(String.format(Locale.US,
                "Copied +%.2f MP   CPU copy %s   submit %s\n",
                delta("displayBackend", "copiedPixels", baseline) / 1_000_000.0,
                duration(delta("displayBackend", "copyNs", baseline)),
                duration(delta("displayBackend", "submitNs", baseline))));

        section(text, "PEN / PREDICTIVE INK");
        timingLine(text, "Input delivery", "ink", "inputDeliveryNs");
        timingLine(text, "Dispatch age", "ink", "dispatchAgeNs");
        timingLine(text, "App draw", "ink", "appDrawNs");
        text.append(String.format(Locale.US,
                "Strokes %,d   segments %,d   app commits %,d\n",
                value("ink", "strokes"), value("ink", "strokeSegments"),
                value("ink", "appCommits")));
        text.append(String.format(Locale.US,
                "Gate release explicit %,d   matched %,d   fallback %,d\n",
                nestedValue("ink", "frameGate", "explicitReleases"),
                nestedValue("ink", "frameGate", "automaticMatches"),
                nestedValue("ink", "frameGate", "fallbackWaitsArmed")));
        return text.toString();
    }

    String compact(MetricsSnapshot baseline, MetricsSnapshot previous, boolean paused) {
        final MetricsSnapshot rateBase = previous == null ? baseline : previous;
        final double seconds = elapsedSeconds(rateBase);
        final long frameDelta = delta("frames", "received", rateBase);
        final long hintedDelta = delta("frames", "hintedPixels", rateBase);
        return String.format(Locale.US,
                "%s   %4.1f frame/s   motion %s\n"
                + "Total        %s / %s p50/p95\n"
                + "Tile differ  %s / %s p50/p95\n"
                + "Panel        %s last   queue %d/%d\n"
                + "Damage       %4.1f%%/frame   skipped +%,d\n"
                + "Full refresh auto +%,d   other +%,d\n"
                + "Ghost flash  +%,d   exact repair +%,d",
                paused ? "PAUSED" : "LIVE", rate(frameDelta, seconds),
                yesNo(value("motion", "active")),
                timing("timingsNs", "total", "recentP50"),
                timing("timingsNs", "total", "recentP95"),
                timing("timingsNs", "tileDiff", "recentP50"),
                timing("timingsNs", "tileDiff", "recentP95"),
                duration(value("panelQueue", "lastExecutionNs")),
                value("panelQueue", "executing"), value("panelQueue", "pending"),
                pixelsPerFramePercent(hintedDelta, frameDelta),
                delta("motion", "skipped", baseline),
                delta("refreshes", "automaticFull", baseline),
                delta("refreshes", "otherFull", baseline),
                delta("motion", "ghostDebtFlashes", baseline),
                delta("motion", "exactRepairs", baseline));
    }

    private void timingLine(StringBuilder text, String label, String section, String child) {
        text.append(String.format(Locale.US, "%-17s %8s / %8s\n", label,
                timing(section, child, "recentP50"),
                timing(section, child, "recentP95")));
    }

    private String timing(String section, String child, String key) {
        return duration(nestedValue(section, child, key));
    }

    private double elapsedSeconds(MetricsSnapshot older) {
        if (older == null) return 1.0;
        return Math.max(0.001, (capturedMs - older.capturedMs) / 1_000.0);
    }

    private static double rate(long delta, double seconds) {
        return delta / Math.max(0.001, seconds);
    }

    private static double percent(long numerator, long denominator) {
        return denominator == 0L ? 0.0 : numerator * 100.0 / denominator;
    }

    private static double pixelsPerFramePercent(long pixels, long frames) {
        return frames == 0L ? 0.0 : pixels * 100.0 / (frames * (double) PANEL_PIXELS);
    }

    private static String duration(long nanoseconds) {
        if (nanoseconds >= 1_000_000_000L)
            return String.format(Locale.US, "%.2fs", nanoseconds / 1_000_000_000.0);
        if (nanoseconds >= 1_000_000L)
            return String.format(Locale.US, "%.1fms", nanoseconds / 1_000_000.0);
        if (nanoseconds >= 1_000L)
            return String.format(Locale.US, "%.1fµs", nanoseconds / 1_000.0);
        return nanoseconds + "ns";
    }

    private String age() {
        final long elapsed = Math.max(0L, SystemClock.elapsedRealtime() - capturedMs);
        return elapsed < 1_000L ? elapsed + "ms" : String.format(Locale.US, "%.1fs", elapsed / 1_000.0);
    }

    private String baselineAge(MetricsSnapshot baseline) {
        if (baseline == null) return "not set";
        final long elapsed = Math.max(0L, capturedMs - baseline.capturedMs);
        return elapsed < 1_000L ? "now" : String.format(Locale.US, "%.0fs ago", elapsed / 1_000.0);
    }

    private static String yesNo(long value) {
        return value == 0L ? "no" : "yes";
    }

    private static void section(StringBuilder text, String title) {
        text.append("\n── ").append(title).append(" ──\n");
    }
}
