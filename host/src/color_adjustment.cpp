// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/color_adjustment.hpp"
#include "rm_android/json_rpc.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>

namespace rm::android {
namespace {

using Matrix = std::array<std::array<double, 3>, 3>;

Matrix multiply(const Matrix& left, const Matrix& right) {
    Matrix out{};
    for (std::size_t row = 0; row < 3; ++row)
        for (std::size_t column = 0; column < 3; ++column)
            for (std::size_t inner = 0; inner < 3; ++inner)
                out[row][column] += left[row][inner] * right[inner][column];
    return out;
}

std::uint8_t clamp_byte(std::int64_t value) noexcept {
    return static_cast<std::uint8_t>(std::clamp<std::int64_t>(value, 0, 255));
}

} // namespace

bool ColorAdjustment::is_neutral() const noexcept {
    return brightness == 0 && contrast == 100 && gamma == 100 &&
           saturation == 100 && hue == 0 && temperature == 0 && tint == 0 &&
           red == 100 && green == 100 && blue == 100;
}

bool ColorAdjustment::mono_is_neutral() const noexcept {
    return brightness == 0 && contrast == 100 && gamma == 100;
}

ColorAdjustment sanitize_color_adjustment(ColorAdjustment value) noexcept {
    value.brightness = std::clamp(value.brightness, -50, 50);
    value.contrast = std::clamp(value.contrast, 50, 150);
    value.gamma = std::clamp(value.gamma, 50, 200);
    value.saturation = std::clamp(value.saturation, 0, 200);
    value.hue = std::clamp(value.hue, -180, 180);
    value.temperature = std::clamp(value.temperature, -100, 100);
    value.tint = std::clamp(value.tint, -100, 100);
    value.red = std::clamp(value.red, 50, 150);
    value.green = std::clamp(value.green, 50, 150);
    value.blue = std::clamp(value.blue, 50, 150);
    return value;
}

ColorAdjustment apply_color_adjustment_json(ColorAdjustment value, std::string_view json) {
    const auto update = [&](std::string_view field, std::int32_t& destination,
                            std::int32_t minimum, std::int32_t maximum) {
        if (const auto parsed = json_integer_field(json, field))
            destination = static_cast<std::int32_t>(
                std::clamp<std::int64_t>(*parsed, minimum, maximum));
    };
    update("brightness", value.brightness, -50, 50);
    update("contrast", value.contrast, 50, 150);
    update("gamma", value.gamma, 50, 200);
    update("saturation", value.saturation, 0, 200);
    update("hue", value.hue, -180, 180);
    update("temperature", value.temperature, -100, 100);
    update("tint", value.tint, -100, 100);
    update("red", value.red, 50, 150);
    update("green", value.green, 50, 150);
    update("blue", value.blue, 50, 150);
    return sanitize_color_adjustment(value);
}

std::string serialize_color_adjustment(const ColorAdjustment& input) {
    const auto value = sanitize_color_adjustment(input);
    std::ostringstream out;
    out << "brightness=" << value.brightness << '\n'
        << "contrast=" << value.contrast << '\n'
        << "gamma=" << value.gamma << '\n'
        << "saturation=" << value.saturation << '\n'
        << "hue=" << value.hue << '\n'
        << "temperature=" << value.temperature << '\n'
        << "tint=" << value.tint << '\n'
        << "red=" << value.red << '\n'
        << "green=" << value.green << '\n'
        << "blue=" << value.blue << '\n';
    return out.str();
}

ColorAdjustment parse_color_adjustment(std::string_view text) {
    ColorAdjustment value;
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        const auto key = line.substr(0, equals);
        try {
            const auto parsed = std::stoi(line.substr(equals + 1));
            if (key == "brightness") value.brightness = parsed;
            else if (key == "contrast") value.contrast = parsed;
            else if (key == "gamma") value.gamma = parsed;
            else if (key == "saturation") value.saturation = parsed;
            else if (key == "hue") value.hue = parsed;
            else if (key == "temperature") value.temperature = parsed;
            else if (key == "tint") value.tint = parsed;
            else if (key == "red") value.red = parsed;
            else if (key == "green") value.green = parsed;
            else if (key == "blue") value.blue = parsed;
        } catch (...) {
            // A malformed field keeps its neutral value; other fields survive.
        }
    }
    return sanitize_color_adjustment(value);
}

ColorTransform::ColorTransform(const ColorAdjustment& input)
    : value_(sanitize_color_adjustment(input)),
      color_neutral_(value_.is_neutral()), mono_neutral_(value_.mono_is_neutral()) {
    const double gamma_value = static_cast<double>(value_.gamma) / 100.0;
    for (std::size_t index = 0; index < gamma_lut_.size(); ++index) {
        const double normalized = static_cast<double>(index) / 255.0;
        gamma_lut_[index] = static_cast<std::uint8_t>(std::clamp(
            std::lround(std::pow(normalized, 1.0 / gamma_value) * 255.0), 0L, 255L));

        const double contrasted =
            (static_cast<double>(index) - 128.0) * value_.contrast / 100.0 + 128.0 +
            value_.brightness * 255.0 / 100.0;
        const auto mono_index = static_cast<std::size_t>(std::clamp(
            std::lround(contrasted), 0L, 255L));
        mono_lut_[index] = gamma_lut_[mono_index];
    }

    constexpr Matrix rgb_to_yiq{{
        {{0.299, 0.587, 0.114}},
        {{0.596, -0.274, -0.322}},
        {{0.211, -0.523, 0.312}},
    }};
    constexpr Matrix yiq_to_rgb{{
        {{1.0, 0.956, 0.621}},
        {{1.0, -0.272, -0.647}},
        {{1.0, -1.106, 1.703}},
    }};
    const double radians = static_cast<double>(value_.hue) *
                           3.14159265358979323846 / 180.0;
    const double cosine = std::cos(radians);
    const double sine = std::sin(radians);
    const double saturation = static_cast<double>(value_.saturation) / 100.0;
    const Matrix hue_saturation{{
        {{1.0, 0.0, 0.0}},
        {{0.0, saturation * cosine, -saturation * sine}},
        {{0.0, saturation * sine, saturation * cosine}},
    }};

    const double temperature = static_cast<double>(value_.temperature) / 100.0;
    const double tint = static_cast<double>(value_.tint) / 100.0;
    const Matrix gains{{
        {{value_.red / 100.0 * (1.0 + 0.25 * temperature + 0.10 * tint), 0.0, 0.0}},
        {{0.0, value_.green / 100.0 * (1.0 - 0.20 * tint), 0.0}},
        {{0.0, 0.0, value_.blue / 100.0 * (1.0 - 0.25 * temperature + 0.10 * tint)}},
    }};
    Matrix combined = multiply(yiq_to_rgb, multiply(hue_saturation,
                                                      multiply(rgb_to_yiq, gains)));
    const double contrast = static_cast<double>(value_.contrast) / 100.0;
    const double common_offset = 128.0 * (1.0 - contrast) +
                                 value_.brightness * 255.0 / 100.0;
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t column = 0; column < 3; ++column) {
            combined[row][column] *= contrast;
            matrix_[row][column] = static_cast<std::int32_t>(
                std::lround(combined[row][column] * kScale));
        }
        offset_[row] = static_cast<std::int32_t>(std::lround(common_offset * kScale));
    }
}

std::array<std::uint8_t, 3> ColorTransform::color(
    std::uint8_t red, std::uint8_t green, std::uint8_t blue) const noexcept {
    const std::array<std::uint8_t, 3> input{{red, green, blue}};
    std::array<std::uint8_t, 3> output{};
    for (std::size_t row = 0; row < 3; ++row) {
        std::int64_t value = offset_[row];
        for (std::size_t column = 0; column < 3; ++column)
            value += static_cast<std::int64_t>(matrix_[row][column]) * input[column];
        const auto clamped = clamp_byte((value + kScale / 2) / kScale);
        output[row] = gamma_lut_[clamped];
    }
    return output;
}

std::uint8_t ColorTransform::mono(
    std::uint8_t red, std::uint8_t green, std::uint8_t blue) const noexcept {
    const auto luminance = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(red) * 77U +
         static_cast<std::uint32_t>(green) * 150U +
         static_cast<std::uint32_t>(blue) * 29U) >> 8U);
    return mono_lut_[luminance];
}

} // namespace rm::android
