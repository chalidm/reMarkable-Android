// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/touch_gesture.hpp"

namespace rm::android {
namespace {
std::int64_t squared_distance(std::int32_t ax, std::int32_t ay,
                              std::int32_t bx, std::int32_t by) noexcept {
    const std::int64_t dx = ax - bx;
    const std::int64_t dy = ay - by;
    return dx * dx + dy * dy;
}
}

TouchGestureDetector::Transition
TouchGestureDetector::on_down(std::int32_t x, std::int32_t y, std::uint64_t t) noexcept {
    down_ = true;
    active_ = false;
    start_x_ = x;
    start_y_ = y;
    start_t_ = t;
    return Transition::none;
}

TouchGestureDetector::Transition
TouchGestureDetector::on_move(std::int32_t x, std::int32_t y, std::uint64_t t) noexcept {
    if (!down_ || active_) return Transition::none;
    // Must have held down for the configured time before a slide can arm; a
    // fling reaches the slide distance before this and is ignored.
    if (t < start_t_ || t - start_t_ < config_.hold_ns) return Transition::none;
    const std::int64_t threshold =
        static_cast<std::int64_t>(config_.slide_px) * config_.slide_px;
    if (squared_distance(x, y, start_x_, start_y_) >= threshold) {
        active_ = true;
        return Transition::activate;
    }
    return Transition::none;
}

TouchGestureDetector::Transition TouchGestureDetector::on_up(std::uint64_t) noexcept {
    const bool was_active = active_;
    down_ = false;
    active_ = false;
    return was_active ? Transition::deactivate : Transition::none;
}

} // namespace rm::android
