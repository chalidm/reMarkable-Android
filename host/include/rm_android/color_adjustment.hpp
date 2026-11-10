// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace rm::android {

/** Per-application colour rendering applied to the canonical Android frame
 * immediately before it is copied into Quill's panel buffer.
 *
 * Integer wire values keep Android SharedPreferences, JSON-RPC, and the host's
 * key=value file exact and locale-independent. Neutral profiles stay on the
 * existing memcpy/luminance fast paths. */
struct ColorAdjustment {
    std::int32_t brightness{};       // -50 .. 50
    std::int32_t contrast{100};      // 50 .. 150 percent
    std::int32_t gamma{100};         // 50 .. 200 (100 == 1.00)
    std::int32_t saturation{100};    // 0 .. 200 percent
    std::int32_t hue{};              // -180 .. 180 degrees
    std::int32_t temperature{};      // -100 (cool) .. 100 (warm)
    std::int32_t tint{};             // -100 (green) .. 100 (magenta)
    std::int32_t red{100};           // 50 .. 150 percent
    std::int32_t green{100};         // 50 .. 150 percent
    std::int32_t blue{100};          // 50 .. 150 percent

    [[nodiscard]] bool operator==(const ColorAdjustment&) const noexcept = default;
    [[nodiscard]] bool is_neutral() const noexcept;
    [[nodiscard]] bool mono_is_neutral() const noexcept;
};

[[nodiscard]] ColorAdjustment sanitize_color_adjustment(ColorAdjustment value) noexcept;
[[nodiscard]] std::string serialize_color_adjustment(const ColorAdjustment& value);
[[nodiscard]] ColorAdjustment parse_color_adjustment(std::string_view text);
// Apply a partial local-control update; clamp int64 wire values before narrowing.
[[nodiscard]] ColorAdjustment apply_color_adjustment_json(
    ColorAdjustment value, std::string_view json);

// RGB565 expands nominal grays with a few channel levels of disagreement.
// Keep that packing noise out of waveform classification while retaining a
// conservative boundary for deliberately chromatic pixels.
inline constexpr std::uint8_t kVisibleChromaDelta = 12;
[[nodiscard]] inline bool has_visible_chroma(
    const std::array<std::uint8_t, 3>& rgb,
    std::uint8_t minimum_delta = kVisibleChromaDelta) noexcept {
    const auto [minimum, maximum] = std::minmax_element(rgb.begin(), rgb.end());
    return static_cast<unsigned>(*maximum) -
               static_cast<unsigned>(*minimum) >= minimum_delta;
}


/** Precompiled fixed-point transform. Construct once per profile change; the
 * hot pixel loop performs no floating-point work or allocation. */
class ColorTransform {
public:
    explicit ColorTransform(const ColorAdjustment& value = {});

    [[nodiscard]] const ColorAdjustment& adjustment() const noexcept { return value_; }
    [[nodiscard]] bool color_is_neutral() const noexcept { return color_neutral_; }
    [[nodiscard]] bool mono_is_neutral() const noexcept { return mono_neutral_; }

    [[nodiscard]] std::array<std::uint8_t, 3> color(
        std::uint8_t red, std::uint8_t green, std::uint8_t blue) const noexcept;
    [[nodiscard]] std::uint8_t mono(
        std::uint8_t red, std::uint8_t green, std::uint8_t blue) const noexcept;

private:
    static constexpr std::int32_t kScale = 1 << 14;
    ColorAdjustment value_{};
    std::array<std::array<std::int32_t, 3>, 3> matrix_{};
    std::array<std::int32_t, 3> offset_{};
    std::array<std::uint8_t, 256> gamma_lut_{};
    std::array<std::uint8_t, 256> mono_lut_{};
    bool color_neutral_{true};
    bool mono_neutral_{true};
};

} // namespace rm::android
