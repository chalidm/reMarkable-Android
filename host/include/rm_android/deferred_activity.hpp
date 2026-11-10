// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>
#include <optional>

namespace rm::android {

struct DeferredActivityHold {
    bool held{};
    // Absolute CLOCK_MONOTONIC/steady-clock deadline. No deadline means an
    // active contact: the waiter must sleep until an input event wakes it.
    std::optional<std::uint64_t> release_ns;
};

// Resolve finger and pen quiet periods independently. Active contacts are
// event-driven; lifted contacts use their absolute last-activity deadlines,
// so a finger veto can never inherit the pen's much longer settle interval.
[[nodiscard]] DeferredActivityHold deferred_activity_hold(
    std::uint64_t now_ns,
    bool finger_down,
    std::uint64_t last_touch_ns,
    std::uint64_t touch_quiet_ns,
    bool pen_down,
    std::uint64_t last_pen_ns,
    std::uint64_t pen_quiet_ns) noexcept;

// A quality settle which follows a slow panel update must not be inserted
// behind that update. Doing so occupies the owner before SurfaceFlinger gets a
// chance to submit the frames it accumulated behind the release fence, and a
// single animation is split into alternating fast and full waveforms. This
// gate first observes a genuinely idle panel, then gives the producer one
// complete quiet interval to catch up. It can only delay an already scheduled
// settle; it never creates work while the display is idle.
[[nodiscard]] DeferredActivityHold deferred_panel_settle_hold(
    std::uint64_t now_ns,
    bool enabled,
    bool frame_in_flight,
    bool panel_busy,
    std::uint64_t last_frame_activity_ns,
    std::uint64_t quiet_ns,
    std::uint64_t busy_retry_ns,
    std::uint64_t& panel_idle_since_ns) noexcept;

} // namespace rm::android
