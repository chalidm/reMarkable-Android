// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/input_transform.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace rm::android {
InputTransform::InputTransform(AxisRange source_x, AxisRange source_y,
                               std::int32_t target_width, std::int32_t target_height)
    : source_x_(source_x), source_y_(source_y), target_width_(target_width),
      target_height_(target_height) {
    if (source_x.maximum <= source_x.minimum || source_y.maximum <= source_y.minimum ||
        target_width <= 0 || target_height <= 0)
        throw std::invalid_argument("invalid input transform ranges");
}

Point InputTransform::map(std::int32_t x, std::int32_t y) const noexcept {
    const auto map_axis = [](std::int32_t value, AxisRange source, std::int32_t target) {
        const auto clamped = std::clamp(value, source.minimum, source.maximum);
        const auto numerator = static_cast<std::int64_t>(clamped - source.minimum) * (target - 1);
        return static_cast<std::int32_t>(numerator / (source.maximum - source.minimum));
    };
    return {map_axis(x, source_x_, target_width_), map_axis(y, source_y_, target_height_)};
}
} // namespace rm::android
