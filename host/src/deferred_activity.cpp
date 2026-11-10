// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/deferred_activity.hpp"

#include <algorithm>
#include <limits>

namespace rm::android {
namespace {

std::optional<std::uint64_t> quiet_deadline(std::uint64_t now_ns,
                                            std::uint64_t last_activity_ns,
                                            std::uint64_t quiet_ns) noexcept {
    if (last_activity_ns == 0 || quiet_ns == 0) return std::nullopt;
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto deadline = last_activity_ns > maximum - quiet_ns
        ? maximum : last_activity_ns + quiet_ns;
    return now_ns < deadline ? std::optional<std::uint64_t>(deadline)
                             : std::nullopt;
}

std::uint64_t saturating_add(std::uint64_t value,
                             std::uint64_t increment) noexcept {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    return value > maximum - increment ? maximum : value + increment;
}

} // namespace

DeferredActivityHold deferred_activity_hold(
    std::uint64_t now_ns,
    bool finger_down,
    std::uint64_t last_touch_ns,
    std::uint64_t touch_quiet_ns,
    bool pen_down,
    std::uint64_t last_pen_ns,
    std::uint64_t pen_quiet_ns) noexcept {
    if (finger_down || pen_down)
        return {.held = true, .release_ns = std::nullopt};

    const auto touch_deadline = quiet_deadline(
        now_ns, last_touch_ns, touch_quiet_ns);
    const auto pen_deadline = quiet_deadline(
        now_ns, last_pen_ns, pen_quiet_ns);
    if (!touch_deadline && !pen_deadline) return {};
    if (!touch_deadline) return {.held = true, .release_ns = pen_deadline};
    if (!pen_deadline) return {.held = true, .release_ns = touch_deadline};
    return {.held = true,
            .release_ns = std::max(*touch_deadline, *pen_deadline)};
}

DeferredActivityHold deferred_panel_settle_hold(
    std::uint64_t now_ns,
    bool enabled,
    bool frame_in_flight,
    bool panel_busy,
    std::uint64_t last_frame_activity_ns,
    std::uint64_t quiet_ns,
    std::uint64_t busy_retry_ns,
    std::uint64_t& panel_idle_since_ns) noexcept {
    if (!enabled) {
        panel_idle_since_ns = 0;
        return {};
    }
    if (frame_in_flight || panel_busy) {
        panel_idle_since_ns = 0;
        return {
            .held = true,
            .release_ns = saturating_add(now_ns, busy_retry_ns),
        };
    }
    if (panel_idle_since_ns == 0) panel_idle_since_ns = now_ns;
    const auto quiet_since = std::max(panel_idle_since_ns,
                                      last_frame_activity_ns);
    const auto deadline = saturating_add(quiet_since, quiet_ns);
    if (now_ns < deadline)
        return {.held = true, .release_ns = deadline};
    return {};
}

} // namespace rm::android
