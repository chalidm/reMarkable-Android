// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>

namespace rm::android {

struct AxisRange {
    std::int32_t minimum{};
    std::int32_t maximum{};
};

struct Point {
    std::int32_t x{};
    std::int32_t y{};
    friend bool operator==(const Point&, const Point&) = default;
};

class InputTransform {
public:
    InputTransform(AxisRange source_x, AxisRange source_y,
                   std::int32_t target_width, std::int32_t target_height);
    [[nodiscard]] Point map(std::int32_t x, std::int32_t y) const noexcept;

private:
    AxisRange source_x_;
    AxisRange source_y_;
    std::int32_t target_width_;
    std::int32_t target_height_;
};

} // namespace rm::android
