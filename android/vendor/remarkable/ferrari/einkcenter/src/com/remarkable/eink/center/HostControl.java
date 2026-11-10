// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.graphics.Rect;
import android.util.Log;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicLong;
import org.json.JSONObject;

/** JSON-RPC client for the host control socket. Best-effort by design: a host
 *  that is briefly unavailable must never crash the watcher or the UI, so every
 *  call returns null / false instead of throwing. */
final class HostControl {
    private static final String TAG = "EinkCenter";
    private static final String CONTROL = "/dev/remarkable/control.sock";
    private static final AtomicLong NEXT_ID = new AtomicLong(1);

    private HostControl() {}

    /** Returns the RPC "result" object, or null on any failure. Blocking; call
     *  off the main thread. */
    static JSONObject call(String method, JSONObject params) {
        return call(method, params, 4000);
    }

    private static JSONObject call(String method, JSONObject params, int timeoutMs) {
        final JSONObject request = new JSONObject();
        try {
            request.put("jsonrpc", "2.0");
            request.put("id", NEXT_ID.getAndIncrement());
            request.put("method", method);
            request.put("params", params == null ? new JSONObject() : params);
        } catch (Exception building) {
            return null;
        }
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(CONTROL, LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(timeoutMs);
            OutputStream output = socket.getOutputStream();
            output.write((request.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            output.flush();
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            String line = reader.readLine();
            if (line == null) return null;
            JSONObject response = new JSONObject(line);
            if (response.has("error")) {
                Log.w(TAG, method + " error: " + response.opt("error"));
                return null;
            }
            return response.optJSONObject("result");
        } catch (Exception error) {
            Log.w(TAG, "host " + method + " failed: " + error.getMessage());
            return null;
        }
    }

    /** Per-app waveform override applied by the foreground watcher. */
    static boolean setMode(String wire) {
        return setMode(wire, false, false, false, false, null);
    }

    /** Foreground lifecycle signal. The cold bit carries only process-lifetime
     * evidence. Package and component identity remain guest-local; the host
     * receives separate anonymous monotonic launch and component edges. */
    static boolean setForegroundMode(String wire, boolean coldStart,
            boolean launchEdge, boolean componentEdge, int readerPages) {
        return setMode(wire, coldStart, launchEdge, componentEdge, false,
                Math.max(0, Math.min(DisplayProfile.MAX_READER_REFRESH_PAGES,
                        readerPages)));
    }

    /** TaskMovedToFront precedes the authoritative top-task snapshot. Tell the
     * host to revoke the previous task's cleanup endpoint immediately; the
     * later foreground call identifies whether this became a launch or merely
     * a same-process component continuation. */
    static boolean noteForegroundTransition(String currentWire) {
        return setMode(currentWire, false, false, false, true, null);
    }

    private static boolean setMode(String wire, boolean coldStart,
            boolean activityEdge, boolean componentEdge, boolean transitionEdge,
            Integer readerPages) {
        final JSONObject params = new JSONObject();
        try {
            params.put("mode", wire);
            params.put("cold_start", coldStart ? 1 : 0);
            params.put("activity_edge", activityEdge ? 1 : 0);
            params.put("component_edge", componentEdge ? 1 : 0);
            params.put("transition_edge", transitionEdge ? 1 : 0);
            // Picker and early-transition writes deliberately omit this field;
            // androidd preserves the last foreground profile value atomically.
            if (readerPages != null) params.put("reader_pages", readerPages);
        } catch (Exception building) {
            return false;
        }
        // This RPC only writes one /run file and signals displayd. Bound the
        // picker path tightly so a missing host cannot leave the UI waiting on
        // the general four-second control timeout.
        return call("eink.setPolicy", params, 500) != null;
    }

    /** Per-app pixel transform. The host applies it to its canonical frame and
     * repaints immediately even when the foreground app is otherwise idle. */
    static boolean setColorAdjustment(ColorProfile profile) {
        return call("eink.setColorAdjustment", profile.toJson(), 700) != null;
    }

    /** Dynamic-mode tuning (tap-hold-slide, animation detection, update delay). */
    /** Refreshes the whole panel now, clearing accumulated ghosting. */
    static boolean fullRefresh() { return call("eink.fullRefresh", null) != null; }

    /** Current-boot Home endpoint. The host's startup gate combines this with
     * provisioning and process readiness before it exposes the first Android
     * frame or accepts touch input. */
    static boolean noteHomeSettled() {
        return call("system.homeSettled", null, 700) != null;
    }

    /** Refreshes the canonical endpoint after the host-observed frame stream
     *  becomes quiet. SystemUI uses this for the binary notification shade,
     *  whose tiles and scrims can commit after its root layout traversal. */
    static boolean settledFullRefresh() {
        return settledFullRefresh(4000);
    }

    /** Picker frame-boundary signal. Unlike a panel update this RPC returns as
     * soon as androidd records the request; keep its main-thread exception
     * tightly bounded so displayd observes it before the corresponding HWC
     * frame can earn an equivalent Color #6 clean. */
    static boolean settledFullRefresh(int timeoutMs) {
        return settledFullRefresh(null, timeoutMs);
    }

    /** Full-panel clean whose quiet boundary follows only frames intersecting
     * the supplied UI band. The region scopes activity; it never scopes the
     * final panel actuator. */
    static boolean settledFullRefresh(Rect activityRegion, int timeoutMs) {
        final JSONObject params = new JSONObject();
        try {
            params.put("settled", 1);
            if (activityRegion != null && !activityRegion.isEmpty()) {
                params.put("x", activityRegion.left);
                params.put("y", activityRegion.top);
                params.put("width", activityRegion.width());
                params.put("height", activityRegion.height());
            }
        } catch (Exception building) { return false; }
        return call("eink.fullRefresh", params, timeoutMs) != null;
    }

    /** Re-presents a monochrome UI surface with the clean local waveform once
     *  its actual guest frames have settled on the host. */
    static boolean settledRegionRefresh(Rect region) {
        if (region == null || region.isEmpty()) return false;
        final JSONObject params = new JSONObject();
        try {
            params.put("x", region.left);
            params.put("y", region.top);
            params.put("width", region.width());
            params.put("height", region.height());
        } catch (Exception building) {
            return false;
        }
        return call("eink.refreshRegion", params, 700) != null;
    }

    static JSONObject getTuning() { return call("eink.getTuning", null); }
    static boolean setTuning(JSONObject params) { return call("eink.setTuning", params) != null; }

    /** Only the per-app fields are sent. androidd merges them with all global
     * gesture/motion/workbench tuning already active in the host file. */
    static boolean setAutoRefresh(boolean enabled, int seconds) {
        final JSONObject params = new JSONObject();
        try {
            params.put(TuningStore.AUTO_REFRESH_ENABLED, enabled ? 1 : 0);
            params.put(TuningStore.AUTO_REFRESH_SECONDS, seconds);
        } catch (Exception building) {
            return false;
        }
        return setTuning(params);
    }

    /** Foreground app's inherited-or-explicit delay, animation and cleanup
     * policy. Gesture and diagnostic tuning remain install-wide. */
    static boolean setAppBehavior(DisplayProfile profile) {
        final JSONObject params = new JSONObject();
        try {
            params.put(TuningStore.UPDATE_DELAY_ENABLED,
                    profile.updateDelayEnabled ? 1 : 0);
            params.put(TuningStore.UPDATE_DELAY_MS, profile.updateDelayMs);
            params.put(TuningStore.ANIMATION_DETECT_ENABLED,
                    profile.animationDetectEnabled ? 1 : 0);
            params.put(TuningStore.ANIMATION_AREA_PERCENT,
                    profile.animationAreaPercent);
            params.put(TuningStore.AUTO_REFRESH_ENABLED,
                    profile.autoRefreshEnabled ? 1 : 0);
            params.put(TuningStore.AUTO_REFRESH_SECONDS,
                    profile.autoRefreshSeconds);
            params.put(TuningStore.REFRESH_AFTER_TAPS,
                    profile.refreshAfterTaps);
        } catch (Exception building) {
            return false;
        }
        return setTuning(params);
    }

    /** Frontlight level as {"value":int,"max":int}, or null when unavailable. */
    static JSONObject getBrightness() { return call("brightness.get", null); }
    static boolean setBrightness(int value) {
        final JSONObject params = new JSONObject();
        try { params.put("value", value); } catch (Exception building) { return false; }
        return call("brightness.set", params) != null;
    }

    /** Firmware palm rejection. Off gives reliable light taps; on protects
     *  against palm contact while writing with the pen. */
    static boolean setPalmRejection(boolean enabled) {
        final JSONObject params = new JSONObject();
        try { params.put("enabled", enabled ? 1 : 0); } catch (Exception building) { return false; }
        return call("touch.setPalmRejection", params) != null;
    }

    /** Hand the rendered standby frame we dropped at the agreed path to the
     *  host. The path itself is fixed on both sides, never sent. */
    static boolean commitStandbyImage() { return call("standby.setImage", null) != null; }

    /** Whether the host has one complete, persistent custom frame selected. */
    static Boolean hasStandbyImage() {
        final JSONObject result = call("standby.status", null);
        return result == null ? null : result.optBoolean("configured", false);
    }

    /** Export the selected frame to the one fixed app-private preview path. */
    static boolean fetchStandbyImage() { return call("standby.getImage", null) != null; }

    /** Remove the custom frame so suspend returns to the transparent default. */
    static boolean clearStandbyImage() { return call("standby.clearImage", null) != null; }

    /** Publish Android's interactive state to the host sleep coordinator.
     *  The periodic caller makes this a lease rather than a sticky bit: if the
     *  guest or this service dies, the host times it out and remains awake. */
    static boolean setScreenOff(boolean off) {
        final JSONObject params = new JSONObject();
        try { params.put("off", off ? 1 : 0); } catch (Exception building) { return false; }
        // This call can run while a SCREEN_OFF broadcast is pending. The host
        // Unix socket normally replies in under a millisecond; a bounded miss
        // must finish the broadcast promptly and leave sleepd fail-closed.
        return call("sleep.setScreen", params, 500) != null;
    }

    static JSONObject wifiStatus() { return call("wifi.status", null); }
    static boolean wifiSetEnabled(boolean enabled) {
        final JSONObject params = new JSONObject();
        try { params.put("enabled", enabled ? 1 : 0); } catch (Exception building) { return false; }
        return call("wifi.setEnabled", params) != null;
    }
}
