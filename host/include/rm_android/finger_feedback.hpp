// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"
#include "rm_android/input_transform.hpp"

#include <cstdint>

namespace rm::android {

// A dual-tone ring remains visible on both light and dark application
// backgrounds while staying small enough for one localized panel update.
inline constexpr std::int32_t kFingerFeedbackOuterRadiusPx = 42;
inline constexpr std::int32_t kFingerFeedbackBlackRingWidthPx = 6;
inline constexpr std::int32_t kFingerFeedbackRingGapPx = 3;
inline constexpr std::int32_t kFingerFeedbackWhiteRingWidthPx = 5;
inline constexpr std::int32_t kFingerFeedbackPaddingPx = 3;

[[nodiscard]] inline Rect finger_feedback_damage(Point center) noexcept {
    constexpr auto extent = kFingerFeedbackOuterRadiusPx +
                            kFingerFeedbackPaddingPx;
    return Rect{center.x - extent, center.y - extent,
                extent * 2 + 1, extent * 2 + 1}
        .clipped(static_cast<std::int32_t>(kDisplayWidth),
                 static_cast<std::int32_t>(kDisplayHeight));
}

} // namespace rm::android
