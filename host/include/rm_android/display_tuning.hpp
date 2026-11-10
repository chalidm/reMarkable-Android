// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/display_policy.hpp"
#include "rm_android/touch_gesture.hpp"

#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>

namespace rm::android {

// The dynamic-mode tuning the E-Ink Center configures, carried over the
// control socket and persisted as a small key=value file that the display
// daemon reloads. Kept header-only and pure so androidd (writer) and displayd
// (reader) share one definition and it can be unit-tested.
struct DisplayTuning {
    // Device-wide standby network policy. Off is the battery-saving default:
    // sleepd disables Android-owned Wi-Fi at the accepted screen-off edge,
    // remembers whether it changed the radio, and restores that prior on-state
    // only after an attended wake.
    bool keep_wifi_awake_during_sleep{false};
    // Immediate, host-rendered confirmation for capacitive finger contact.
    // This is deliberately independent of the selected app waveform and of
    // the marker input path: displayd draws and restores one small region with
    // mono_fast, while stylus events never enter the touch-device observer.
    bool finger_feedback_enabled{false};
    // Drag -> transient quick (mono_fast) mode. The hold defaults to
    // zero so an ordinary scroll arms it immediately; raising it makes the
    // gesture deliberate (hold, then slide) instead.
    bool gesture_enabled{false};
    std::uint64_t gesture_hold_ns{0};
    // In raw touch units. The panel reports 2064x2832 against a 1620x2160
    // screen, so this is roughly 60 screen pixels.
    std::int32_t gesture_slide_px{80};
    // Large-area animation detection -> mono_fast.
    bool animation_detect_enabled{false};
    double animation_area_fraction{0.5};
    // Post-action delay: hold panel updates for this long after a touch, then render
    // only the settled frame (skips animation frames).
    bool update_delay_enabled{false};
    std::uint64_t update_delay_ns{0};
    // Damage-driven de-ghosting. The interval is an anti-strobe floor after
    // actual changed-pixel debt, never a periodic reason to flash by itself.
    bool auto_full_refresh_enabled{true};
    std::uint64_t auto_full_refresh_interval_ns{30'000'000'000ULL};
    // Optional interaction-count cleanup. Zero disables it. A completed
    // primary-finger tap earns one count; pen contacts and drags never do.
    // displayd still requires a real post-contact pixel change and a quiet
    // frame endpoint before it actuates the full refresh.
    std::uint32_t refresh_after_taps{0};
    // Automatic full-refresh debt. Percent is measured against one complete
    // panel: 800 means eight panel-equivalents of accumulated changed area.
    // The separate 30-second interval prevents this stricter correctness
    // bound from turning into a full-colour flash storm.
    std::uint32_t ghost_debt_percent{800};
    std::uint32_t ghost_debt_present_count{300};
    // Quality/animation settle gates used by DisplayPolicy.
    std::uint64_t settle_interval_ns{180'000'000ULL};
    std::uint64_t full_refresh_idle_ns{500'000'000ULL};
    std::uint64_t animation_detection_window_ns{250'000'000ULL};
    std::uint64_t animation_quiet_interval_ns{250'000'000ULL};
    std::uint32_t small_update_area_percent{15};
    std::uint64_t small_update_window_ns{1'500'000'000ULL};
    // Minimum spacing between repeated activity-debt refreshes while one app
    // remains foreground. The first clean after an app edge is not delayed.
    std::uint64_t override_full_refresh_interval_ns{6'000'000'000ULL};
    // Fast motion waveform residue required before its terminal exact repair
    // earns a full-colour flash. 800 means eight panel-equivalents; zero
    // disables only the motion-earned flash, never the exact terminal repair.
    std::uint32_t motion_flash_debt_percent{800};
    // Double-tap anywhere to force a full refresh.

    [[nodiscard]] TouchGestureDetector::Config gesture_config() const noexcept {
        return {gesture_hold_ns, gesture_slide_px};
    }
    [[nodiscard]] DynamicModeConfig dynamic_config() const noexcept {
        DynamicModeConfig config;
        config.animation_detect_enabled = animation_detect_enabled;
        config.animation_area_fraction = animation_area_fraction;
        config.auto_full_refresh_enabled = auto_full_refresh_enabled;
        config.auto_full_refresh_interval_ns = auto_full_refresh_interval_ns;
        config.full_refresh_changed_pixels =
            static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight * ghost_debt_percent / 100U;
        config.full_refresh_present_count = ghost_debt_present_count;
        config.settle_interval_ns = settle_interval_ns;
        config.full_refresh_idle_ns = full_refresh_idle_ns;
        config.animation_detection_window_ns = animation_detection_window_ns;
        config.animation_quiet_interval_ns = animation_quiet_interval_ns;
        config.small_update_area_fraction =
            static_cast<double>(small_update_area_percent) / 100.0;
        config.small_update_window_ns = small_update_window_ns;
        config.override_full_refresh_interval_ns = override_full_refresh_interval_ns;
        return config;
    }
};

// Return the part of a configured post-touch delay that is still owed. This
// admission rule is deliberately independent of the latest-frame motion
// implementation: enabling that production path must not silently disable a
// user-visible setting. Real drags leave MotionAction::normal before reaching
// this helper; forced refreshes and predictive-ink hand-offs remain immediate.
[[nodiscard]] inline std::uint64_t update_delay_remaining_ns(
    const DisplayTuning& tuning, bool normal_motion, bool force_refresh,
    bool commits_ink, std::uint64_t last_touch_ns,
    std::uint64_t now_ns) noexcept {
    if (!tuning.update_delay_enabled || tuning.update_delay_ns == 0 ||
        !normal_motion || force_refresh || commits_ink || last_touch_ns == 0)
        return 0;
    const auto elapsed_ns = now_ns > last_touch_ns ? now_ns - last_touch_ns : 0;
    return elapsed_ns < tuning.update_delay_ns
        ? tuning.update_delay_ns - elapsed_ns : 0;
}

[[nodiscard]] inline std::string serialize_display_tuning(const DisplayTuning& tuning) {
    std::ostringstream out;
    out << "keep_wifi_awake_during_sleep="
        << (tuning.keep_wifi_awake_during_sleep ? 1 : 0) << '\n'
        << "finger_feedback_enabled=" << (tuning.finger_feedback_enabled ? 1 : 0) << '\n'
        << "gesture_enabled=" << (tuning.gesture_enabled ? 1 : 0) << '\n'
        << "gesture_hold_ns=" << tuning.gesture_hold_ns << '\n'
        << "gesture_slide_px=" << tuning.gesture_slide_px << '\n'
        << "animation_detect_enabled=" << (tuning.animation_detect_enabled ? 1 : 0) << '\n'
        << "animation_area_fraction=" << tuning.animation_area_fraction << '\n'
        << "update_delay_enabled=" << (tuning.update_delay_enabled ? 1 : 0) << '\n'
        << "update_delay_ns=" << tuning.update_delay_ns << '\n'
        << "auto_full_refresh_enabled=" << (tuning.auto_full_refresh_enabled ? 1 : 0) << '\n'
        << "auto_full_refresh_interval_ns=" << tuning.auto_full_refresh_interval_ns << '\n'
        << "refresh_after_taps=" << tuning.refresh_after_taps << '\n'
        << "ghost_debt_percent=" << tuning.ghost_debt_percent << '\n'
        << "ghost_debt_present_count=" << tuning.ghost_debt_present_count << '\n'
        << "settle_interval_ns=" << tuning.settle_interval_ns << '\n'
        << "full_refresh_idle_ns=" << tuning.full_refresh_idle_ns << '\n'
        << "animation_detection_window_ns=" << tuning.animation_detection_window_ns << '\n'
        << "animation_quiet_interval_ns=" << tuning.animation_quiet_interval_ns << '\n'
        << "small_update_area_percent=" << tuning.small_update_area_percent << '\n'
        << "small_update_window_ns=" << tuning.small_update_window_ns << '\n'
        << "override_full_refresh_interval_ns=" << tuning.override_full_refresh_interval_ns << '\n'
        << "motion_flash_debt_percent=" << tuning.motion_flash_debt_percent << '\n';
    return out.str();
}

[[nodiscard]] inline DisplayTuning parse_display_tuning(std::string_view text) {
    DisplayTuning tuning;
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = line.substr(0, equals);
        const std::string value = line.substr(equals + 1);
        try {
            if (key == "keep_wifi_awake_during_sleep")
                tuning.keep_wifi_awake_during_sleep = std::stoi(value) != 0;
            else if (key == "finger_feedback_enabled")
                tuning.finger_feedback_enabled = std::stoi(value) != 0;
            else if (key == "gesture_enabled") tuning.gesture_enabled = std::stoi(value) != 0;
            else if (key == "gesture_hold_ns") tuning.gesture_hold_ns = std::stoull(value);
            else if (key == "gesture_slide_px") tuning.gesture_slide_px = std::stoi(value);
            else if (key == "animation_detect_enabled")
                tuning.animation_detect_enabled = std::stoi(value) != 0;
            else if (key == "animation_area_fraction") {
                const double parsed = std::stod(value);
                if (parsed > 0.0 && parsed <= 1.0) tuning.animation_area_fraction = parsed;
            } else if (key == "update_delay_enabled")
                tuning.update_delay_enabled = std::stoi(value) != 0;
            else if (key == "update_delay_ns") tuning.update_delay_ns = std::stoull(value);
            else if (key == "auto_full_refresh_enabled")
                tuning.auto_full_refresh_enabled = std::stoi(value) != 0;
            else if (key == "auto_full_refresh_interval_ns")
                tuning.auto_full_refresh_interval_ns = std::stoull(value);
            else if (key == "refresh_after_taps") {
                const auto parsed = std::stoull(value);
                if (parsed <= 1000)
                    tuning.refresh_after_taps = static_cast<std::uint32_t>(parsed);
            }
            else if (key == "ghost_debt_percent") {
                const auto parsed = std::stoull(value);
                if (parsed >= 1 && parsed <= 100000) {
                    tuning.ghost_debt_percent = static_cast<std::uint32_t>(parsed);
                }
            } else if (key == "ghost_debt_present_count") {
                const auto parsed = std::stoull(value);
                if (parsed >= 1 && parsed <= 100000) {
                    tuning.ghost_debt_present_count = static_cast<std::uint32_t>(parsed);
                }
            } else if (key == "settle_interval_ns") {
                const auto parsed = std::stoull(value);
                if (parsed <= 5'000'000'000ULL) tuning.settle_interval_ns = parsed;
            } else if (key == "full_refresh_idle_ns") {
                const auto parsed = std::stoull(value);
                if (parsed <= 60'000'000'000ULL) tuning.full_refresh_idle_ns = parsed;
            } else if (key == "animation_detection_window_ns") {
                const auto parsed = std::stoull(value);
                if (parsed <= 5'000'000'000ULL) tuning.animation_detection_window_ns = parsed;
            } else if (key == "animation_quiet_interval_ns") {
                const auto parsed = std::stoull(value);
                if (parsed <= 5'000'000'000ULL) tuning.animation_quiet_interval_ns = parsed;
            } else if (key == "small_update_area_percent") {
                const auto parsed = std::stoull(value);
                if (parsed >= 1 && parsed <= 100) {
                    tuning.small_update_area_percent = static_cast<std::uint32_t>(parsed);
                }
            } else if (key == "small_update_window_ns") {
                const auto parsed = std::stoull(value);
                if (parsed <= 10'000'000'000ULL) tuning.small_update_window_ns = parsed;
            } else if (key == "override_full_refresh_interval_ns") {
                const auto parsed = std::stoull(value);
                if (parsed >= 1'000'000'000ULL && parsed <= 3'600'000'000'000ULL)
                    tuning.override_full_refresh_interval_ns = parsed;
            } else if (key == "motion_flash_debt_percent") {
                const auto parsed = std::stoull(value);
                if (parsed <= 100000)
                    tuning.motion_flash_debt_percent = static_cast<std::uint32_t>(parsed);
            }
        } catch (...) {
            // Ignore a malformed value; keep the default for that key.
        }
    }
    return tuning;
}

// Single-owner state machine used by displayd's touch observer. Configuration
// changes and successful full refreshes reset the partial count, so a count
// can never leak from one foreground app into the next one.
class TapRefreshCounter {
public:
    void set_threshold(std::uint32_t threshold) noexcept {
        if (threshold_ == threshold) return;
        threshold_ = threshold;
        completed_taps_ = 0;
    }

    [[nodiscard]] bool completed_tap() noexcept {
        if (threshold_ == 0) return false;
        ++completed_taps_;
        if (completed_taps_ < threshold_) return false;
        completed_taps_ = 0;
        return true;
    }

    void reset() noexcept { completed_taps_ = 0; }
    [[nodiscard]] std::uint32_t threshold() const noexcept { return threshold_; }
    [[nodiscard]] std::uint32_t completed_taps() const noexcept {
        return completed_taps_;
    }

private:
    std::uint32_t threshold_{};
    std::uint32_t completed_taps_{};
};

[[nodiscard]] inline constexpr bool tap_refresh_response_qualifies(
    std::uint64_t baseline_change_ns, std::uint64_t request_ns,
    std::uint64_t observed_change_ns, std::uint64_t response_window_ns) noexcept {
    return observed_change_ns > baseline_change_ns &&
           (observed_change_ns <= request_ns ||
            observed_change_ns - request_ns <= response_window_ns);
}

} // namespace rm::android
