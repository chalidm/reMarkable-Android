// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>

namespace rm::android {

// Detects the "tap, hold, then slide" gesture the E-Ink Center uses to arm the
// quick (mono_fast) waveform while scrolling (docs/EINK_UI.md). Kept
// IO-free so the state machine is unit-testable: the display daemon feeds it
// raw touch samples and acts on the transitions it returns.
//
// A quick fling never holds long enough to arm; a long-press holds but never
// slides, so it does not interfere with app long-press menus. Only a
// deliberate hold-then-drag activates.
class TouchGestureDetector {
public:
    struct Config {
        std::uint64_t hold_ns{300'000'000ULL}; // finger must stay down this long first
        std::int32_t slide_px{80};             // then move at least this far to arm
    };

    enum class Transition {
        none,
        activate,   // quick mode should turn on
        deactivate, // quick mode should turn off
    };

    TouchGestureDetector() = default;
    explicit TouchGestureDetector(Config config) : config_(config) {}
    void set_config(const Config& config) noexcept { config_ = config; }

    [[nodiscard]] Transition on_down(std::int32_t x, std::int32_t y, std::uint64_t t) noexcept;
    [[nodiscard]] Transition on_move(std::int32_t x, std::int32_t y, std::uint64_t t) noexcept;
    [[nodiscard]] Transition on_up(std::uint64_t t) noexcept;
    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    Config config_{};
    bool down_{};
    bool active_{};
    std::int32_t start_x_{};
    std::int32_t start_y_{};
    std::uint64_t start_t_{};
};

} // namespace rm::android
