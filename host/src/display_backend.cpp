// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "display_backend.hpp"
#include "rm_android/finger_feedback.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

namespace rm::android {
namespace {

std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool disable_vendor_auto_pmode_requested() {
    const char* configured =
        std::getenv("RM_DISPLAYD_DISABLE_VENDOR_AUTO_PMODE");
    return configured != nullptr && configured[0] == '1' &&
           configured[1] == '\0';
}

int color_clean_small_screen_mode() {
    static const int mode = [] {
        const char* configured =
            std::getenv("RM_DISPLAYD_COLOR_CLEAN_SMALL_WAVEFORM");
        const std::string_view value = configured == nullptr
            ? std::string_view{"pen"} : std::string_view{configured};
        if (value == "pen") return 0;
        if (value == "mono") return 1;
        if (value == "animation") return 2;
        if (value == "ui") return 3;
        if (value == "content") return 4;
        std::cerr << "quill: invalid RM_DISPLAYD_COLOR_CLEAN_SMALL_WAVEFORM='"
                  << value << "' (expected pen, mono, animation, ui, or content);"
                  << " using pen\n";
        return 0;
    }();
    return mode;
}

const char* color_clean_small_screen_mode_name(int mode) {
    switch (mode) {
    case 0: return "pen";
    case 1: return "mono";
    case 2: return "animation";
    case 3: return "ui";
    case 4: return "content";
    default: return "pen";
    }
}

/** True for the waveform classes that are supposed to look monochrome. */
bool is_monochrome(UpdateMode mode) {
    return mode == UpdateMode::mono_fast || mode == UpdateMode::mono_quality;
}

std::optional<std::filesystem::path> vcom_state_path() {
    static std::optional<std::filesystem::path> cached = []()
        -> std::optional<std::filesystem::path> {
        std::error_code failure;
        const std::filesystem::path root{"/sys/class/regulator"};
        if (!std::filesystem::is_directory(root, failure)) return std::nullopt;
        for (const auto& entry : std::filesystem::directory_iterator(root, failure)) {
            if (failure) break;
            std::ifstream name(entry.path() / "name");
            std::string text;
            if (!name || !std::getline(name, text)) continue;
            if (text == "VCOM") return entry.path() / "state";
        }
        return std::nullopt;
    }();
    return cached;
}

std::atomic_bool vcom_check_in_flight{false};

void schedule_vcom_check(const char* reason) {
    // VCOM is disabled at rest and energised only while a waveform drives, so
    // a post-completion sample cannot detect the known panel-power wedge.
    // Sample from submission and report only a complete drive window in which
    // VCOM never became enabled.
    if (vcom_check_in_flight.exchange(true)) return;
    const auto state_path = vcom_state_path();
    if (!state_path) {
        vcom_check_in_flight = false;
        return;
    }
    std::thread([path = *state_path, reason = std::string(reason)] {
        for (int sample = 0; sample < 55; ++sample) {
            std::ifstream state(path);
            std::string value;
            if (state && std::getline(state, value) && value == "enabled") {
                vcom_check_in_flight = false;
                return;
            }
            std::this_thread::sleep_for(
                std::chrono::milliseconds(sample < 20 ? 50 : 200));
        }
        std::cerr << "PANEL POWER FAULT: VCOM never energised across a driven"
                  << " waveform reason=" << reason << '\n';
        vcom_check_in_flight = false;
    }).detach();
}

void copy_damage(std::span<std::byte> destination, std::span<const std::byte> source,
                 std::span<const Rect> damage, std::uint32_t destination_stride = kDisplayStride,
                 PixelFormat format = PixelFormat::xrgb8888, bool desaturate = false,
                 const ColorTransform& transform = ColorTransform{}) {
    const auto source_bpp = bytes_per_pixel(format);
    const auto source_stride = packed_row_stride(kDisplayWidth, format);
    for (const auto& candidate : damage) {
        const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
        // Never trust the source span to cover the panel: a direct-FD present
        // maps whatever buffer the guest handed over, and a mapping shorter
        // than the claimed damage would be read out of bounds here. A short
        // frame is a dropped rect, not a crash.
        if (rect.width <= 0 || rect.height <= 0) continue;
        const auto last_row_end =
            static_cast<std::size_t>(rect.y + rect.height - 1) * source_stride +
            (static_cast<std::size_t>(rect.x) + static_cast<std::size_t>(rect.width)) *
                source_bpp;
        const auto destination_end =
            static_cast<std::size_t>(rect.y + rect.height - 1) * destination_stride +
            (static_cast<std::size_t>(rect.x) + static_cast<std::size_t>(rect.width)) *
                kBytesPerPixel;
        if (last_row_end > source.size() || destination_end > destination.size()) {
            std::cerr << "copy_damage: rect exceeds frame mapping ("
                      << last_row_end << " > " << source.size() << "); dropped\n";
            continue;
        }
        for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
            const auto offset = static_cast<std::size_t>(y) * source_stride +
                                static_cast<std::size_t>(rect.x) * source_bpp;
            const auto destination_offset = static_cast<std::size_t>(y) * destination_stride +
                                            static_cast<std::size_t>(rect.x) * kBytesPerPixel;
            if (!desaturate && format == PixelFormat::xrgb8888 &&
                transform.color_is_neutral()) {
                std::memcpy(destination.data() + destination_offset, source.data() + offset,
                            static_cast<std::size_t>(rect.width) * kBytesPerPixel);
                continue;
            }
            // The mono waveforms drive the panel differently but do not convert
            // the content: handing them colour pixels renders a colour image
            // through a faster waveform, which is why the "mono" modes were
            // indistinguishable from the colour ones on the panel. Flatten the
            // pixels to luminance so the mode looks like what it claims to be.
            // Rec. 601 weights in integer arithmetic; the buffer is BGRA.
            for (std::int32_t x = 0; x < rect.width; ++x) {
                const auto pixel = offset + static_cast<std::size_t>(x) * source_bpp;
                const auto out = destination_offset + static_cast<std::size_t>(x) * kBytesPerPixel;
                std::uint32_t red = 0;
                std::uint32_t green = 0;
                std::uint32_t blue = 0;
                std::byte ignored{0xff};
                if (format == PixelFormat::rgb565) {
                    std::uint16_t packed = 0;
                    std::memcpy(&packed, source.data() + pixel, sizeof(packed));
                    const auto expanded = expand_rgb565(packed);
                    blue = expanded & 0xffU;
                    green = (expanded >> 8U) & 0xffU;
                    red = (expanded >> 16U) & 0xffU;
                } else {
                    const auto blue_index = format == PixelFormat::rgba8888 ? 2U : 0U;
                    const auto red_index = format == PixelFormat::rgba8888 ? 0U : 2U;
                    blue = static_cast<std::uint32_t>(source[pixel + blue_index]);
                    green = static_cast<std::uint32_t>(source[pixel + 1]);
                    red = static_cast<std::uint32_t>(source[pixel + red_index]);
                    ignored = source[pixel + 3];
                }
                if (desaturate) {
                    auto luma = transform.mono(
                        static_cast<std::uint8_t>(red),
                        static_cast<std::uint8_t>(green),
                        static_cast<std::uint8_t>(blue));
                    destination[out] = static_cast<std::byte>(luma);
                    destination[out + 1] = static_cast<std::byte>(luma);
                    destination[out + 2] = static_cast<std::byte>(luma);
                } else {
                    auto adjusted = transform.color_is_neutral()
                        ? std::array<std::uint8_t, 3>{
                              static_cast<std::uint8_t>(red),
                              static_cast<std::uint8_t>(green),
                              static_cast<std::uint8_t>(blue)}
                        : transform.color(static_cast<std::uint8_t>(red),
                                          static_cast<std::uint8_t>(green),
                                          static_cast<std::uint8_t>(blue));
                    destination[out] = static_cast<std::byte>(adjusted[2]);
                    destination[out + 1] = static_cast<std::byte>(adjusted[1]);
                    destination[out + 2] = static_cast<std::byte>(adjusted[0]);
                }
                destination[out + 3] = ignored;
            }
        }
    }
}

bool composite_rgba_overlay(std::span<std::byte> destination,
                            std::uint32_t destination_stride,
                            std::span<const std::byte> overlay,
                            std::string& error) {
    const auto overlay_stride = static_cast<std::size_t>(kDisplayWidth) * 4U;
    const auto expected_overlay = overlay_stride * kDisplayHeight;
    const auto required_destination =
        static_cast<std::size_t>(destination_stride) * kDisplayHeight;
    if (overlay.size() != expected_overlay) {
        error = "standby overlay is not exactly one visible RGBA frame";
        return false;
    }
    if (destination_stride < kDisplayStride ||
        destination.size() < required_destination) {
        error = "standby overlay destination has incompatible geometry";
        return false;
    }

    for (std::uint32_t y = 0; y < kDisplayHeight; ++y) {
        const auto source_row = static_cast<std::size_t>(y) * overlay_stride;
        const auto destination_row = static_cast<std::size_t>(y) *
                                     destination_stride;
        for (std::uint32_t x = 0; x < kDisplayWidth; ++x) {
            const auto source = source_row + static_cast<std::size_t>(x) * 4U;
            const unsigned alpha = std::to_integer<unsigned>(overlay[source + 3U]);
            if (alpha == 0U) continue;
            const auto output = destination_row + static_cast<std::size_t>(x) * 4U;
            const unsigned inverse = 255U - alpha;
            // Overlay storage is RGBA while Quill and the simulator retain
            // their framebuffer in panel-order BGRA/XRGB.
            const std::array<std::size_t, 3> source_channels{
                source + 2U, source + 1U, source};
            for (std::size_t channel = 0; channel < source_channels.size(); ++channel) {
                const unsigned foreground =
                    std::to_integer<unsigned>(overlay[source_channels[channel]]);
                const unsigned background =
                    std::to_integer<unsigned>(destination[output + channel]);
                destination[output + channel] = static_cast<std::byte>(
                    (foreground * alpha + background * inverse + 127U) / 255U);
            }
        }
    }
    return true;
}

struct WaveformBatch {
    UpdateMode mode{UpdateMode::color};
    std::vector<Rect> damage;
};

bool adjusted_region_has_color(std::span<const std::byte> frame, const Rect& candidate,
                               PixelFormat format, const ColorTransform& transform) {
    // RGB565 cannot encode most neutral grays with identical expanded
    // channels (for example 50% gray becomes approximately 132/130/132).
    // Treating that packing error as pigment made nominally monochrome clocks
    // take the colour waveform. A visible 12-level channel spread remains a
    // deliberately conservative chroma boundary for system-strip pixels.
    const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
    if (rect.empty()) return false;
    const auto source_bpp = bytes_per_pixel(format);
    const auto source_stride = packed_row_stride(kDisplayWidth, format);
    for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
        for (std::int32_t x = rect.x; x < rect.x + rect.width; ++x) {
            const auto offset = static_cast<std::size_t>(y) * source_stride +
                                static_cast<std::size_t>(x) * source_bpp;
            if (offset + source_bpp > frame.size()) return true;
            std::uint8_t red = 0;
            std::uint8_t green = 0;
            std::uint8_t blue = 0;
            if (format == PixelFormat::rgb565) {
                std::uint16_t packed = 0;
                std::memcpy(&packed, frame.data() + offset, sizeof(packed));
                const auto expanded = expand_rgb565(packed);
                blue = static_cast<std::uint8_t>(expanded);
                green = static_cast<std::uint8_t>(expanded >> 8U);
                red = static_cast<std::uint8_t>(expanded >> 16U);
            } else {
                const auto blue_index = format == PixelFormat::rgba8888 ? 2U : 0U;
                const auto red_index = format == PixelFormat::rgba8888 ? 0U : 2U;
                red = std::to_integer<std::uint8_t>(frame[offset + red_index]);
                green = std::to_integer<std::uint8_t>(frame[offset + 1U]);
                blue = std::to_integer<std::uint8_t>(frame[offset + blue_index]);
            }
            const auto adjusted = transform.color(red, green, blue);
            if (has_visible_chroma(adjusted))
                return true;
        }
    }
    return false;
}

std::vector<WaveformBatch> waveform_batches(
    std::span<const std::byte> frame, std::span<const Rect> damage,
    PixelFormat format, UpdateMode base_mode, const ColorTransform& transform,
    const PanelJobContext& context) {
    if (base_mode == UpdateMode::color_full ||
        !context.per_region_waveforms ||
        context.content_bottom <= context.content_top) {
        return {{base_mode, coalesce_damage_for_submission(damage)}};
    }
    if (base_mode == UpdateMode::ui_preserve_color) {
        // Preserve application damage pixel-for-pixel. The precise complete
        // scan exists specifically to avoid pulling an unchanged coloured
        // background through another waveform; split only at the band edges
        // here instead of using the normalizing system-band helper.
        std::vector<Rect> precise_content;
        for (const auto& candidate : damage) {
            const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
            if (rect.empty()) continue;
            const auto top = std::max(rect.y, context.content_top);
            const auto bottom = std::min(
                rect.y + rect.height, context.content_bottom);
            if (bottom > top)
                precise_content.push_back(
                    {rect.x, top, rect.width, bottom - top});
        }
        std::vector<WaveformBatch> result;
        if (!precise_content.empty()) {
            result.push_back({
                base_mode,
                coalesce_precise_damage_for_submission(precise_content)});
        }
        auto reliable_strips = reliable_system_strip_damage(
            damage, context.content_top, context.content_bottom);
        if (!reliable_strips.empty()) {
            result.push_back({UpdateMode::system_ui_preserve_color,
                              std::move(reliable_strips)});
        }
        return result;
    }

    auto split = split_damage_at_system_bands(
        damage, context.content_top, context.content_bottom);

    std::vector<Rect> neutral_strips;
    std::vector<Rect> color_strips;
    for (const auto& rect : split.strips) {
        const bool color_destination = base_mode == UpdateMode::color &&
                                       !context.monochrome_output;
        (color_destination && adjusted_region_has_color(frame, rect, format, transform)
             ? color_strips
             : neutral_strips)
            .push_back(rect);
    }

    std::vector<WaveformBatch> result;
    if (!split.content.empty())
        result.push_back({base_mode,
                          coalesce_damage_for_submission(split.content)});
    if (!neutral_strips.empty()) {
        auto reliable_strips = reliable_system_strip_damage(
            neutral_strips, context.content_top, context.content_bottom);
        if (!reliable_strips.empty()) {
            // A colour destination still retains its source bytes; only the
            // actuator becomes static UI. Explicit monochrome modes keep
            // their luminance-output contract through mono_quality.
            result.push_back({
                base_mode == UpdateMode::color && !context.monochrome_output
                    ? UpdateMode::system_ui_preserve_color
                    : UpdateMode::mono_quality,
                std::move(reliable_strips)});
        }
    }
    if (!color_strips.empty())
        result.push_back({UpdateMode::color,
                          coalesce_damage_for_submission(color_strips)});
    return result;
}

Rect draw_ink(std::span<std::byte> framebuffer, std::uint32_t stride,
              const InkEventWire& segment, bool monochrome_output = false) {
    std::int32_t x0 = segment.from_x;
    std::int32_t y0 = segment.from_y;
    const std::int32_t x1 = segment.to_x;
    const std::int32_t y1 = segment.to_y;
    const std::int32_t radius = std::max<std::int32_t>(1, segment.width_px / 2);
    const std::int32_t dx = std::abs(x1 - x0);
    const std::int32_t sx = x0 < x1 ? 1 : -1;
    const std::int32_t dy = -std::abs(y1 - y0);
    const std::int32_t sy = y0 < y1 ? 1 : -1;
    std::int32_t line_error = dx + dy;
    std::uint32_t pixel = (segment.rgba & 0x00ffffffU) | 0xff000000U;
    if (monochrome_output) {
        const auto red = (pixel >> 16U) & 0xffU;
        const auto green = (pixel >> 8U) & 0xffU;
        const auto blue = pixel & 0xffU;
        const auto luma = (77U * red + 150U * green + 29U * blue + 128U) >> 8U;
        pixel = 0xff000000U | (luma << 16U) | (luma << 8U) | luma;
    }
    for (;;) {
        const auto left = std::max<std::int32_t>(0, x0 - radius);
        const auto right = std::min<std::int32_t>(kDisplayWidth - 1, x0 + radius);
        const auto top = std::max<std::int32_t>(0, y0 - radius);
        const auto bottom = std::min<std::int32_t>(kDisplayHeight - 1, y0 + radius);
        for (std::int32_t yy = top; yy <= bottom && left <= right; ++yy) {
            auto* row = reinterpret_cast<std::uint32_t*>(
                framebuffer.data() + static_cast<std::size_t>(yy) * stride) + left;
            std::fill(row, row + (right - left + 1), pixel);
        }
        if (x0 == x1 && y0 == y1) break;
        const auto twice_error = 2 * line_error;
        if (twice_error >= dy) { line_error += dy; x0 += sx; }
        if (twice_error <= dx) { line_error += dx; y0 += sy; }
    }
    const auto left = std::min(segment.from_x, segment.to_x) - radius - 1;
    const auto top = std::min(segment.from_y, segment.to_y) - radius - 1;
    const auto right = std::max(segment.from_x, segment.to_x) + radius + 2;
    const auto bottom = std::max(segment.from_y, segment.to_y) + radius + 2;
    return Rect{left, top, right - left, bottom - top}.clipped(kDisplayWidth, kDisplayHeight);
}

bool copy_feedback_background(std::span<std::byte> destination,
                              std::span<const std::byte> source,
                              const Rect& damage, std::uint32_t destination_stride,
                              PixelFormat format, const ColorTransform& transform,
                              bool monochrome_output, std::string& error) {
    const auto rect = damage.clipped(kDisplayWidth, kDisplayHeight);
    if (rect.empty() || rect != damage) {
        error = "finger feedback damage is outside the display";
        return false;
    }
    const auto row_bytes = static_cast<std::size_t>(rect.width) * kBytesPerPixel;
    const auto required = row_bytes * static_cast<std::size_t>(rect.height);
    if (source.size() != required) {
        error = "finger feedback background has the wrong size";
        return false;
    }
    const auto destination_end =
        static_cast<std::size_t>(rect.y + rect.height - 1) * destination_stride +
        (static_cast<std::size_t>(rect.x) + static_cast<std::size_t>(rect.width)) *
            kBytesPerPixel;
    if (destination_end > destination.size()) {
        error = "finger feedback exceeds the panel buffer";
        return false;
    }
    for (std::int32_t row = 0; row < rect.height; ++row) {
        const auto source_offset = static_cast<std::size_t>(row) * row_bytes;
        const auto destination_offset =
            static_cast<std::size_t>(rect.y + row) * destination_stride +
            static_cast<std::size_t>(rect.x) * kBytesPerPixel;
        if (!monochrome_output && format == PixelFormat::xrgb8888 &&
            transform.color_is_neutral()) {
            std::memcpy(destination.data() + destination_offset,
                        source.data() + source_offset, row_bytes);
            continue;
        }
        for (std::int32_t column = 0; column < rect.width; ++column) {
            const auto input = source_offset +
                               static_cast<std::size_t>(column) * kBytesPerPixel;
            const auto output = destination_offset +
                                static_cast<std::size_t>(column) * kBytesPerPixel;
            const auto blue_index = format == PixelFormat::rgba8888 ? 2U : 0U;
            const auto red_index = format == PixelFormat::rgba8888 ? 0U : 2U;
            const auto red = std::to_integer<std::uint8_t>(
                source[input + red_index]);
            const auto green = std::to_integer<std::uint8_t>(
                source[input + 1U]);
            const auto blue = std::to_integer<std::uint8_t>(
                source[input + blue_index]);
            if (monochrome_output) {
                const auto luma = transform.mono(red, green, blue);
                destination[output] = static_cast<std::byte>(luma);
                destination[output + 1U] = static_cast<std::byte>(luma);
                destination[output + 2U] = static_cast<std::byte>(luma);
            } else {
                const auto adjusted = transform.color(red, green, blue);
                destination[output] = static_cast<std::byte>(adjusted[2]);
                destination[output + 1U] = static_cast<std::byte>(adjusted[1]);
                destination[output + 2U] = static_cast<std::byte>(adjusted[0]);
            }
            destination[output + 3U] = std::byte{0xff};
        }
    }
    return true;
}

void draw_finger_feedback(std::span<std::byte> framebuffer,
                          std::uint32_t stride, const Rect& damage,
                          std::int32_t center_x, std::int32_t center_y) {
    constexpr auto black_inner = kFingerFeedbackOuterRadiusPx -
                                 kFingerFeedbackBlackRingWidthPx;
    constexpr auto white_outer = black_inner - kFingerFeedbackRingGapPx;
    constexpr auto white_inner = white_outer - kFingerFeedbackWhiteRingWidthPx;
    constexpr auto outer_squared =
        kFingerFeedbackOuterRadiusPx * kFingerFeedbackOuterRadiusPx;
    constexpr auto black_inner_squared = black_inner * black_inner;
    constexpr auto white_outer_squared = white_outer * white_outer;
    constexpr auto white_inner_squared = white_inner * white_inner;
    constexpr std::uint32_t black = 0xff000000U;
    constexpr std::uint32_t white = 0xffffffffU;

    for (std::int32_t y = damage.y; y < damage.y + damage.height; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(
            framebuffer.data() + static_cast<std::size_t>(y) * stride);
        const auto dy = y - center_y;
        for (std::int32_t x = damage.x; x < damage.x + damage.width; ++x) {
            const auto dx = x - center_x;
            const auto distance = dx * dx + dy * dy;
            if (distance <= outer_squared && distance >= black_inner_squared)
                row[x] = black;
            else if (distance <= white_outer_squared &&
                     distance >= white_inner_squared)
                row[x] = white;
        }
    }
}

class SimulatorBackend final : public DisplayBackend {
public:
    SimulatorBackend(std::string output_directory, bool write_frames,
                     bool retain_standby_base)
        : output_directory_(std::move(output_directory)), write_frames_(write_frames),
          framebuffer_(static_cast<std::size_t>(kDisplayStride) * kDisplayHeight),
          retain_standby_base_(retain_standby_base) {}

    bool initialize(std::string& error) override {
        if (output_directory_.empty()) output_directory_ = ".";
        std::error_code code;
        std::filesystem::create_directories(output_directory_, code);
        if (code) {
            error = "cannot create simulator output directory: " + code.message();
            return false;
        }
        log_.open(std::filesystem::path(output_directory_) / "updates.jsonl",
                  std::ios::out | std::ios::trunc);
        if (!log_) {
            error = "cannot create simulator update log";
            return false;
        }
        return true;
    }

    bool update(std::span<const std::byte> frame, std::span<const Rect> damage,
                PixelFormat format, UpdateMode mode, std::uint64_t sequence,
                std::string& error, const ColorAdjustment& adjustment,
                const PanelJobContext& context,
                PanelCleanupMethod* applied_cleanup_method) override {
        if (frame.size() != static_cast<std::size_t>(
                packed_row_stride(kDisplayWidth, format)) * kDisplayHeight) {
            error = "simulator received a frame with the wrong size";
            return false;
        }
        const auto copy_begin = std::chrono::steady_clock::now();
        const ColorTransform transform(adjustment);
        const auto batches = waveform_batches(frame, damage, format, mode,
                                              transform, context);
        std::vector<Rect> submitted;
        for (const auto& batch : batches) {
            copy_damage(framebuffer_, frame, batch.damage, kDisplayStride, format,
                        context.monochrome_output || is_monochrome(batch.mode),
                        transform);
            submitted.insert(submitted.end(), batch.damage.begin(), batch.damage.end());
        }
        const auto copy_end = std::chrono::steady_clock::now();
        const bool result = log_update(damage, mode, sequence, false, error);
        const auto submit_end = std::chrono::steady_clock::now();
        record_stats(damage, submitted, copy_begin, copy_end, submit_end);
        if (applied_cleanup_method != nullptr) {
            *applied_cleanup_method = mode == UpdateMode::color_full
                ? (context.cleanup_method == PanelCleanupMethod::none
                    ? PanelCleanupMethod::color_full : context.cleanup_method)
                : PanelCleanupMethod::none;
        }
        if (result) {
            frame_presented_ = true;
            capture_standby_base(framebuffer_, submitted);
        }
        return result;
    }

    bool refresh(std::span<const Rect> damage, UpdateMode mode,
                 std::uint64_t sequence, std::string& error) override {
        const auto begin = std::chrono::steady_clock::now();
        const bool result = log_update(damage, mode, sequence, true, error);
        const auto end = std::chrono::steady_clock::now();
        ++stats_.updates;
        stats_.input_rects += damage.size();
        stats_.submitted_rects += damage.size();
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
        return result;
    }

    bool present_standby_overlay(std::span<const std::byte> rgba_overlay,
                                 std::uint64_t sequence,
                                 std::string& error) override {
        if (!frame_presented_) {
            error = "no submitted panel frame is available for the standby overlay";
            return false;
        }
        const auto copy_begin = std::chrono::steady_clock::now();
        if (!restore_standby_base(framebuffer_, error)) return false;
        if (!composite_rgba_overlay(framebuffer_, kDisplayStride,
                                    rgba_overlay, error))
            return false;
        const auto copy_end = std::chrono::steady_clock::now();
        const std::array<Rect, 1> whole{{
            {0, 0, static_cast<std::int32_t>(kDisplayWidth),
             static_cast<std::int32_t>(kDisplayHeight)}}};
        const bool result = log_update(whole, UpdateMode::color_full,
                                       sequence, false, error);
        const auto submit_end = std::chrono::steady_clock::now();
        record_stats(whole, whole, copy_begin, copy_end, submit_end);
        return result;
    }

    bool ink(std::span<const InkEventWire> segments, std::string& error,
             const ColorAdjustment&, bool monochrome_output) override {
        const auto begin = std::chrono::steady_clock::now();
        std::vector<Rect> damage;
        for (const auto& segment : segments) {
            damage.push_back(draw_ink(framebuffer_, kDisplayStride, segment,
                                      monochrome_output));
        }
        damage = normalize_damage(damage);
        if (damage.empty()) { error = "ink segments are outside the display"; return false; }
        log_ << "{\"inkSegments\":" << segments.size() << ",\"mode\":\"mono-fast\"}\n";
        log_.flush();
        const auto end = std::chrono::steady_clock::now();
        ++stats_.updates;
        stats_.input_rects += damage.size();
        stats_.submitted_rects += damage.size();
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
        const bool result = static_cast<bool>(log_);
        if (result) capture_standby_base(framebuffer_, damage);
        return result;
    }

    bool finger_feedback(std::span<const std::byte> background, Rect damage,
                         PixelFormat format, std::int32_t center_x,
                         std::int32_t center_y, bool visible,
                         std::string& error,
                         const ColorAdjustment& adjustment,
                         bool monochrome_output) override {
        const auto begin = std::chrono::steady_clock::now();
        const ColorTransform transform(adjustment);
        if (!copy_feedback_background(framebuffer_, background, damage,
                                      kDisplayStride, format, transform,
                                      monochrome_output, error))
            return false;
        if (visible)
            draw_finger_feedback(framebuffer_, kDisplayStride, damage,
                                 center_x, center_y);
        log_ << "{\"fingerFeedback\":\"" << (visible ? "show" : "hide")
             << "\",\"mode\":\"mono-fast\",\"damage\":["
             << damage.x << ',' << damage.y << ',' << damage.width << ','
             << damage.height << "]}\n";
        log_.flush();
        const auto end = std::chrono::steady_clock::now();
        ++stats_.updates;
        ++stats_.input_rects;
        ++stats_.submitted_rects;
        stats_.copied_pixels += static_cast<std::uint64_t>(damage.width) *
                                damage.height;
        stats_.copy_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
        if (!log_) {
            error = "failed writing simulator finger feedback";
            return false;
        }
        capture_standby_base(framebuffer_, std::span<const Rect>(&damage, 1));
        return true;
    }

    void set_standby_base_frozen(bool frozen) override {
        if (!retain_standby_base_) return;
        std::lock_guard lock(standby_base_mutex_);
        if (frozen && !standby_base_frozen_) {
            standby_base_.assign(framebuffer_.begin(), framebuffer_.end());
            standby_base_valid_ = frame_presented_;
        }
        standby_base_frozen_ = frozen;
    }

    bool enqueue_latest(std::span<const std::byte> frame,
                        std::span<const Rect> damage,
                        PixelFormat format, UpdateMode mode,
                        std::uint64_t sequence,
                        std::span<const InkEventWire> overlay,
                        bool /*terminal*/, bool /*automatic_full_refresh*/,
                        std::uint64_t /*interaction_generation*/,
                        std::string& error, bool* queued,
                        const ColorAdjustment& adjustment,
                        const PanelJobContext& context) override {
        if (queued != nullptr) *queued = false;
        if (!update(frame, damage, format, mode, sequence, error, adjustment,
                    context, nullptr)) return false;
        if (!overlay.empty() &&
            !ink(overlay, error, adjustment, context.monochrome_output))
            return false;
        if (queued != nullptr) *queued = true;
        return true;
    }
    void begin_interaction(std::uint64_t) override {}
    void end_interaction(std::uint64_t) override {}

    std::vector<Rect> cancel_pending_latest() override { return {}; }
    std::vector<Rect> cancel_pending_refresh(FullRefreshCause) override { return {}; }
    PanelQueueSnapshot panel_queue() const override { return {}; }
    std::vector<PanelCompletion> take_panel_completions() override { return {}; }
    bool take_async_error(std::string&) override { return false; }

    BackendMetricSnapshot stats() override { return stats_; }

private:
    void capture_standby_base(std::span<const std::byte> source,
                              std::span<const Rect> damage) {
        if (!retain_standby_base_) return;
        std::lock_guard lock(standby_base_mutex_);
        if (standby_base_frozen_) return;
        if (standby_base_.size() != source.size()) {
            standby_base_.assign(source.begin(), source.end());
            standby_base_valid_ = true;
            return;
        }
        for (const auto& candidate : damage) {
            const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
            if (rect.empty()) continue;
            const auto bytes = static_cast<std::size_t>(rect.width) * kBytesPerPixel;
            for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
                const auto offset = static_cast<std::size_t>(y) * kDisplayStride +
                                    static_cast<std::size_t>(rect.x) * kBytesPerPixel;
                std::memcpy(standby_base_.data() + offset,
                            source.data() + offset, bytes);
            }
        }
        standby_base_valid_ = true;
    }

    bool restore_standby_base(std::span<std::byte> destination,
                              std::string& error) {
        if (!retain_standby_base_) return true;
        std::lock_guard lock(standby_base_mutex_);
        if (!standby_base_valid_ || standby_base_.size() != destination.size()) {
            error = "no frozen panel frame is available for the standby overlay";
            return false;
        }
        std::memcpy(destination.data(), standby_base_.data(), destination.size());
        return true;
    }

    void record_stats(std::span<const Rect> input, std::span<const Rect> submitted,
                      std::chrono::steady_clock::time_point copy_begin,
                      std::chrono::steady_clock::time_point copy_end,
                      std::chrono::steady_clock::time_point submit_end) {
        ++stats_.updates;
        stats_.input_rects += input.size();
        stats_.submitted_rects += submitted.size();
        for (const auto& rect : input)
            stats_.copied_pixels += static_cast<std::uint64_t>(rect.width) * rect.height;
        stats_.copy_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(copy_end - copy_begin).count());
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(submit_end - copy_end).count());
    }
    bool log_update(std::span<const Rect> damage, UpdateMode mode, std::uint64_t sequence,
                    bool refresh_only, std::string& error) {
        log_ << "{\"sequence\":" << sequence << ",\"mode\":\"" << update_mode_name(mode)
             << "\",\"refreshOnly\":" << (refresh_only ? "true" : "false")
             << ",\"damage\":[";
        for (std::size_t i = 0; i < damage.size(); ++i) {
            if (i != 0) log_ << ',';
            log_ << '[' << damage[i].x << ',' << damage[i].y << ',' << damage[i].width << ','
                 << damage[i].height << ']';
        }
        log_ << "]}\n";
        log_.flush();
        if (!log_) {
            error = "failed writing simulator update log";
            return false;
        }
        if (write_frames_ && !write_ppm(sequence, error)) return false;
        return true;
    }
    bool write_ppm(std::uint64_t sequence, std::string& error) {
        const auto name = "frame-" + std::to_string(sequence) + ".ppm";
        std::ofstream output(std::filesystem::path(output_directory_) / name,
                             std::ios::out | std::ios::binary | std::ios::trunc);
        if (!output) { error = "cannot create simulator PPM frame"; return false; }
        output << "P6\n" << kDisplayWidth << ' ' << kDisplayHeight << "\n255\n";
        for (std::uint32_t y = 0; y < kDisplayHeight; ++y) {
            for (std::uint32_t x = 0; x < kDisplayWidth; ++x) {
                const auto offset = static_cast<std::size_t>(y) * kDisplayStride + x * 4U;
                const char rgb[3]{static_cast<char>(framebuffer_[offset + 2]),
                                  static_cast<char>(framebuffer_[offset + 1]),
                                  static_cast<char>(framebuffer_[offset])};
                output.write(rgb, sizeof(rgb));
            }
        }
        if (!output) { error = "failed writing simulator PPM frame"; return false; }
        return true;
    }

    std::string output_directory_;
    bool write_frames_;
    std::vector<std::byte> framebuffer_;
    const bool retain_standby_base_{};
    std::mutex standby_base_mutex_;
    std::vector<std::byte> standby_base_;
    bool standby_base_frozen_{};
    bool standby_base_valid_{};
    std::ofstream log_;
    BackendMetricSnapshot stats_{};
    bool frame_presented_{};
};

class QuillBackend final : public DisplayBackend {
public:
    explicit QuillBackend(std::string path, bool retain_standby_base)
        : path_(std::move(path)), retain_standby_base_(retain_standby_base),
          startup_started_(std::chrono::steady_clock::now()) {}
    ~QuillBackend() override { if (handle_ != nullptr) ::dlclose(handle_); }

    bool initialize(std::string& error) override {
        log_startup_phase("quill-dlopen-begin");
        handle_ = ::dlopen(path_.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle_ == nullptr) { error = std::string("dlopen Quill: ") + ::dlerror(); return false; }
        log_startup_phase("quill-dlopen-complete");
        if (!symbol(init_, "quill_init", error) || !symbol(width_, "quill_width", error) ||
            !symbol(height_, "quill_height", error) || !symbol(stride_, "quill_stride", error) ||
            !symbol(format_, "quill_format", error) || !symbol(buffer_, "quill_buffer", error) ||
            !symbol(mono_fast_, "quill_swap_mono_fast", error) ||
            !symbol(mono_quality_, "quill_swap_mono_quality", error) ||
            !symbol(mono_gray_, "quill_swap_ex", error) ||
            !symbol(color_, "quill_swap_color", error) ||
            !symbol(color_full_, "quill_swap_color_full", error) ||
            !symbol(wait_idle_, "quill_wait_idle", error) ||
            !symbol(process_events_, "quill_process_events", error)) return false;
        optional_symbol(disable_auto_pmode_, "quill_disable_auto_pmode");
        // GhostControl is deliberately optional. A stock/library variation
        // must not prevent displayd startup; Clean #5 records a visible
        // color-full fallback when the capability is absent.
        optional_symbol(ghost_available_, "quill_ghost_control_available");
        optional_symbol(ghost_bleach_now_, "quill_ghost_bleach_now");
        if ((ghost_available_ == nullptr) != (ghost_bleach_now_ == nullptr)) {
            ghost_available_ = nullptr;
            ghost_bleach_now_ = nullptr;
        }
        log_startup_phase("quill-symbols-ready");
        log_startup_phase("quill-init-begin");
        const int init_result = init_();
        log_startup_phase("quill-init-returned");
        if (init_result != 0 ||
            width_() != static_cast<int>(kPanelBufferWidth) ||
            height_() != static_cast<int>(kDisplayHeight) ||
            stride_() < static_cast<int>(kPanelBufferStride) ||
            format_() != 4 || buffer_() == nullptr) {
            error = "Quill initialized with incompatible framebuffer geometry";
            return false;
        }
        if (disable_vendor_auto_pmode_requested()) {
            if (disable_auto_pmode_ == nullptr) {
                std::cerr << "quill: requested ACEP2 PMode suppression is unavailable;"
                             " retaining vendor behavior\n";
            } else {
                const int result = disable_auto_pmode_();
                if (result != 0) {
                    std::cerr << "quill: ACEP2 PMode suppression rejected ("
                              << result << "); retaining vendor behavior\n";
                }
            }
        }
        const auto small_mode = color_clean_small_screen_mode();
        std::cerr << "quill: Color clean exact-small app-content waveform="
                  << color_clean_small_screen_mode_name(small_mode)
                  << " vendor_mode=" << small_mode
                  << "; system-strip waveform=ui padded_cell=8\n";
        log_startup_phase("framebuffer-ready");
        return true;
    }

    bool update(std::span<const std::byte> frame, std::span<const Rect> damage,
                PixelFormat format, UpdateMode mode, std::uint64_t /*sequence*/,
                std::string& error, const ColorAdjustment& adjustment,
                const PanelJobContext& context,
                PanelCleanupMethod* applied_cleanup_method) override {
        if (frame.size() != static_cast<std::size_t>(
                packed_row_stride(kDisplayWidth, format)) * kDisplayHeight) {
            error = "Quill backend received a frame with the wrong size"; return false;
        }
        std::span<std::byte> target(reinterpret_cast<std::byte*>(buffer_()),
                                    static_cast<std::size_t>(stride_()) * kDisplayHeight);
        const auto copy_begin = std::chrono::steady_clock::now();
        if (transform_.adjustment() != sanitize_color_adjustment(adjustment))
            transform_ = ColorTransform(adjustment);
        const auto batches = waveform_batches(frame, damage, format, mode,
                                              transform_, context);
        std::vector<Rect> submitted;
        for (const auto& batch : batches) {
            copy_damage(target, frame, batch.damage,
                        static_cast<std::uint32_t>(stride_()), format,
                        context.monochrome_output || is_monochrome(batch.mode),
                        transform_);
            submitted.insert(submitted.end(), batch.damage.begin(), batch.damage.end());
        }
        const auto copy_end = std::chrono::steady_clock::now();
        PanelCleanupMethod applied = PanelCleanupMethod::none;
        bool result = true;
        for (const auto& batch : batches) {
            if (!swap(batch.damage, batch.mode, context.cleanup_method,
                      error, &applied)) {
                result = false;
                break;
            }
        }
        if (applied_cleanup_method != nullptr) *applied_cleanup_method = applied;
        const auto submit_end = std::chrono::steady_clock::now();
        record_stats(damage, submitted, copy_begin, copy_end, submit_end);
        if (result) capture_standby_base(target, submitted);
        return result;
    }

    bool refresh(std::span<const Rect> damage, UpdateMode mode,
                 std::uint64_t /*sequence*/, std::string& error) override {
        const auto begin = std::chrono::steady_clock::now();
        const auto submitted = mode == UpdateMode::ui_preserve_color
            ? coalesce_precise_damage_for_submission(damage)
            : coalesce_damage_for_submission(damage);
        const bool result = swap(submitted, mode, PanelCleanupMethod::none,
                                 error, nullptr);
        const auto end = std::chrono::steady_clock::now();
        ++stats_.updates;
        stats_.input_rects += damage.size();
        stats_.submitted_rects += submitted.size();
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
        return result;
    }

    bool present_standby_overlay(std::span<const std::byte> rgba_overlay,
                                 std::uint64_t /*sequence*/,
                                 std::string& error) override {
        if (!first_swap_complete_) {
            error = "no submitted panel frame is available for the standby overlay";
            return false;
        }
        std::span<std::byte> target(reinterpret_cast<std::byte*>(buffer_()),
                                    static_cast<std::size_t>(stride_()) *
                                        kDisplayHeight);
        const auto copy_begin = std::chrono::steady_clock::now();
        if (!restore_standby_base(target, error)) return false;
        if (!composite_rgba_overlay(target, static_cast<std::uint32_t>(stride_()),
                                    rgba_overlay, error))
            return false;
        const auto copy_end = std::chrono::steady_clock::now();
        const std::array<Rect, 1> whole{{
            {0, 0, static_cast<std::int32_t>(kDisplayWidth),
             static_cast<std::int32_t>(kDisplayHeight)}}};
        const bool result = swap(whole, UpdateMode::color_full,
                                 PanelCleanupMethod::color_full,
                                 error, nullptr);
        const auto submit_end = std::chrono::steady_clock::now();
        record_stats(whole, whole, copy_begin, copy_end, submit_end);
        return result;
    }

    bool ink(std::span<const InkEventWire> segments, std::string& error,
             const ColorAdjustment&, bool monochrome_output) override {
        const auto begin = std::chrono::steady_clock::now();
        std::span<std::byte> target(reinterpret_cast<std::byte*>(buffer_()),
                                    static_cast<std::size_t>(stride_()) * kDisplayHeight);
        Rect damage;
        for (const auto& segment : segments) {
            damage = damage.united(
                draw_ink(target, static_cast<std::uint32_t>(stride_()), segment,
                         monochrome_output));
        }
        damage = damage.clipped(kDisplayWidth, kDisplayHeight);
        if (damage.empty()) { error = "predictive ink is outside the display"; return false; }
        const bool result = swap(std::span<const Rect>(&damage, 1),
                                 UpdateMode::mono_fast,
                                 PanelCleanupMethod::none, error, nullptr);
        const auto end = std::chrono::steady_clock::now();
        ++stats_.updates;
        ++stats_.input_rects;
        ++stats_.submitted_rects;
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
        if (result)
            capture_standby_base(target, std::span<const Rect>(&damage, 1));
        return result;
    }

    bool finger_feedback(std::span<const std::byte> background, Rect damage,
                         PixelFormat format, std::int32_t center_x,
                         std::int32_t center_y, bool visible,
                         std::string& error,
                         const ColorAdjustment& adjustment,
                         bool monochrome_output) override {
        std::span<std::byte> target(reinterpret_cast<std::byte*>(buffer_()),
                                    static_cast<std::size_t>(stride_()) *
                                        kDisplayHeight);
        if (transform_.adjustment() != sanitize_color_adjustment(adjustment))
            transform_ = ColorTransform(adjustment);
        const auto copy_begin = std::chrono::steady_clock::now();
        if (!copy_feedback_background(target, background, damage,
                                      static_cast<std::uint32_t>(stride_()),
                                      format, transform_, monochrome_output,
                                      error))
            return false;
        if (visible)
            draw_finger_feedback(target, static_cast<std::uint32_t>(stride_()),
                                 damage, center_x, center_y);
        const auto copy_end = std::chrono::steady_clock::now();
        const bool result = swap(std::span<const Rect>(&damage, 1),
                                 UpdateMode::mono_fast,
                                 PanelCleanupMethod::none, error, nullptr);
        const auto submit_end = std::chrono::steady_clock::now();
        record_stats(std::span<const Rect>(&damage, 1),
                     std::span<const Rect>(&damage, 1),
                     copy_begin, copy_end, submit_end);
        if (result)
            capture_standby_base(target, std::span<const Rect>(&damage, 1));
        return result;
    }

    void set_standby_base_frozen(bool frozen) override {
        if (!retain_standby_base_) return;
        std::lock_guard lock(standby_base_mutex_);
        if (frozen && !standby_base_frozen_) {
            const auto bytes = static_cast<std::size_t>(stride_()) *
                               kDisplayHeight;
            const auto* source = reinterpret_cast<const std::byte*>(buffer_());
            if (first_swap_complete_ && source != nullptr) {
                standby_base_.assign(source, source + bytes);
                standby_base_valid_ = true;
            } else {
                standby_base_.clear();
                standby_base_valid_ = false;
            }
        }
        standby_base_frozen_ = frozen;
    }

    bool enqueue_latest(std::span<const std::byte> frame,
                        std::span<const Rect> damage,
                        PixelFormat format, UpdateMode mode,
                        std::uint64_t sequence,
                        std::span<const InkEventWire> overlay,
                        bool /*terminal*/, bool /*automatic_full_refresh*/,
                        std::uint64_t /*interaction_generation*/,
                        std::string& error, bool* queued,
                        const ColorAdjustment& adjustment,
                        const PanelJobContext& context) override {
        if (queued != nullptr) *queued = false;
        if (!update(frame, damage, format, mode, sequence, error, adjustment,
                    context, nullptr)) return false;
        if (!overlay.empty() &&
            !ink(overlay, error, adjustment, context.monochrome_output))
            return false;
        if (queued != nullptr) *queued = true;
        return true;
    }
    void begin_interaction(std::uint64_t) override {}
    void end_interaction(std::uint64_t) override {}

    std::vector<Rect> cancel_pending_latest() override { return {}; }
    std::vector<Rect> cancel_pending_refresh(FullRefreshCause) override { return {}; }
    PanelQueueSnapshot panel_queue() const override { return {}; }
    std::vector<PanelCompletion> take_panel_completions() override { return {}; }
    bool take_async_error(std::string&) override { return false; }

    void pump() override {
        if (process_events_ != nullptr) process_events_();
    }

    BackendMetricSnapshot stats() override { return stats_; }

private:
    void capture_standby_base(std::span<const std::byte> source,
                              std::span<const Rect> damage) {
        if (!retain_standby_base_) return;
        std::lock_guard lock(standby_base_mutex_);
        if (standby_base_frozen_) return;
        if (standby_base_.size() != source.size()) {
            standby_base_.assign(source.begin(), source.end());
            standby_base_valid_ = true;
            return;
        }
        const auto stride = static_cast<std::size_t>(stride_());
        for (const auto& candidate : damage) {
            const auto rect = candidate.clipped(kDisplayWidth, kDisplayHeight);
            if (rect.empty()) continue;
            const auto bytes = static_cast<std::size_t>(rect.width) * kBytesPerPixel;
            for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
                const auto offset = static_cast<std::size_t>(y) * stride +
                                    static_cast<std::size_t>(rect.x) * kBytesPerPixel;
                std::memcpy(standby_base_.data() + offset,
                            source.data() + offset, bytes);
            }
        }
        standby_base_valid_ = true;
    }

    bool restore_standby_base(std::span<std::byte> destination,
                              std::string& error) {
        if (!retain_standby_base_) return true;
        std::lock_guard lock(standby_base_mutex_);
        if (!standby_base_valid_ || standby_base_.size() != destination.size()) {
            error = "no frozen panel frame is available for the standby overlay";
            return false;
        }
        std::memcpy(destination.data(), standby_base_.data(), destination.size());
        return true;
    }

    void record_stats(std::span<const Rect> input, std::span<const Rect> submitted,
                      std::chrono::steady_clock::time_point copy_begin,
                      std::chrono::steady_clock::time_point copy_end,
                      std::chrono::steady_clock::time_point submit_end) {
        ++stats_.updates;
        stats_.input_rects += input.size();
        stats_.submitted_rects += submitted.size();
        for (const auto& rect : input)
            stats_.copied_pixels += static_cast<std::uint64_t>(rect.width) * rect.height;
        stats_.copy_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(copy_end - copy_begin).count());
        stats_.submit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(submit_end - copy_end).count());
    }
    bool swap(std::span<const Rect> damage, UpdateMode mode,
              PanelCleanupMethod requested_cleanup, std::string& error,
              PanelCleanupMethod* applied_cleanup) {
        if (applied_cleanup != nullptr)
            *applied_cleanup = PanelCleanupMethod::none;
        const bool first_swap = !first_swap_complete_;
        const bool full_swap = mode == UpdateMode::color_full;
        if (first_swap) log_startup_phase("first-swap-begin");
        // Diagnostic: journal every submitted rectangle with its waveform, so
        // "which operation drove the bars" is measured rather than inferred.
        static const bool log_swaps = [] {
            const char* value = std::getenv("RM_DISPLAYD_LOG_SWAPS");
            return value != nullptr && value[0] == '1';
        }();
        if (log_swaps) {
            std::string line = "swap: ";
            line += update_mode_name(mode);
            for (const auto& rect : damage) {
                line += " [" + std::to_string(rect.x) + ',' +
                        std::to_string(rect.y) + ' ' +
                        std::to_string(rect.width) + 'x' +
                        std::to_string(rect.height) + ']';
            }
            std::cerr << line << '\n';
        }
        const auto normalized_cleanup = full_swap
            ? (requested_cleanup == PanelCleanupMethod::none
                ? PanelCleanupMethod::color_full : requested_cleanup)
            : PanelCleanupMethod::none;
        const bool ghost_requested =
            normalized_cleanup == PanelCleanupMethod::ghost_bleach_now ||
            normalized_cleanup == PanelCleanupMethod::ghost_bleach_then_color_full;
        if (full_swap || first_swap)
            schedule_vcom_check(
                normalized_cleanup ==
                        PanelCleanupMethod::ghost_bleach_then_color_full
                    ? "ghost-bleach-then-color-full"
                    : normalized_cleanup == PanelCleanupMethod::ghost_bleach_now
                        ? "ghost-bleach-now"
                    : full_swap ? "color-full" : "first-swap");

        if (full_swap && ghost_requested) {
            const bool available = ghost_available_ != nullptr &&
                ghost_bleach_now_ != nullptr && ghost_available_() != 0;
            if (available) {
                const auto ghost_begin = std::chrono::steady_clock::now();
                const int ghost_result = ghost_bleach_now_();
                if (ghost_result != 0) {
                    error = "Quill GhostControl(BleachNow) failed (" +
                            std::to_string(ghost_result) + ")";
                    return false;
                }
                const int ghost_wait_result = wait_idle_();
                const auto ghost_end = std::chrono::steady_clock::now();
                if (ghost_wait_result != 0) {
                    error = "Quill could not synchronize GhostControl (" +
                            std::to_string(ghost_wait_result) + ")";
                    return false;
                }
                if (normalized_cleanup ==
                    PanelCleanupMethod::ghost_bleach_then_color_full) {
                    const auto color_begin = std::chrono::steady_clock::now();
                    const auto token = color_full_(0, 0, kDisplayWidth, kDisplayHeight);
                    if (token == 0) {
                        error = "Quill rejected color-full after GhostControl";
                        return false;
                    }
                    const int color_wait_result = wait_idle_();
                    const auto color_end = std::chrono::steady_clock::now();
                    if (color_wait_result != 0) {
                        error = "Quill could not synchronize color-full after GhostControl (" +
                                std::to_string(color_wait_result) + ")";
                        return false;
                    }
                    if (applied_cleanup != nullptr) {
                        *applied_cleanup =
                            PanelCleanupMethod::ghost_bleach_then_color_full;
                    }
                    std::cerr << "quill: ghost-bleach-then-color-full synchronized "
                              << "ghost_ms="
                              << std::chrono::duration_cast<std::chrono::milliseconds>(
                                     ghost_end - ghost_begin).count()
                              << " color_full_ms="
                              << std::chrono::duration_cast<std::chrono::milliseconds>(
                                     color_end - color_begin).count() << '\n';
                } else {
                    if (applied_cleanup != nullptr)
                        *applied_cleanup = PanelCleanupMethod::ghost_bleach_now;
                    std::cerr << "quill: ghost-bleach-now synchronized elapsed_ms="
                              << std::chrono::duration_cast<std::chrono::milliseconds>(
                                     ghost_end - ghost_begin).count() << '\n';
                }
            } else {
                std::cerr << "quill: GhostControl unavailable; falling back to color-full\n";
                const auto token = color_full_(0, 0, kDisplayWidth, kDisplayHeight);
                if (token == 0) {
                    error = "Quill rejected the GhostControl fallback update";
                    return false;
                }
                if (applied_cleanup != nullptr)
                    *applied_cleanup = PanelCleanupMethod::color_full;
                const auto wait_begin = std::chrono::steady_clock::now();
                const int wait_result = wait_idle_();
                const auto wait_end = std::chrono::steady_clock::now();
                if (wait_result != 0) {
                    error = "Quill could not synchronize the GhostControl fallback (" +
                            std::to_string(wait_result) + ")";
                    return false;
                }
                std::cerr << "quill: color-full fallback synchronized elapsed_ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                 wait_end - wait_begin).count() << '\n';
            }
            if (first_swap) {
                log_startup_phase("waveform-ready");
                log_startup_phase("first-swap-complete");
                first_swap_complete_ = true;
            }
            return true;
        }
        for (const auto& rect : damage) {
            unsigned long token = 0;
            switch (mode) {
            case UpdateMode::mono_fast:
                token = mono_fast_(rect.x, rect.y, rect.width, rect.height); break;
            case UpdateMode::mono_quality:
                token = mono_quality_(rect.x, rect.y, rect.width, rect.height); break;
            case UpdateMode::ui_preserve_color:
                // This exception is admitted only when every changed target
                // pixel is neutral. Content, UI and Mono all pull otherwise
                // untouched colour pigment darker on a settled ACEP scene.
                // Pen is the narrowest stock actuator. Keep the choice behind
                // a process-start option so each vendor waveform remains a
                // reversible on-glass A/B without changing the classifier.
                token = mono_gray_(rect.x, rect.y, rect.width, rect.height,
                                   color_clean_small_screen_mode(), 0, 0);
                break;
            case UpdateMode::system_ui_preserve_color:
                // SystemUI's bars are neutral and isolated from application
                // colour by waveform_batches(). Drive the compact padded
                // region with the vendor's static-UI class, but retain the
                // source pixels exactly rather than applying mono output
                // conditioning. This reliably advances clocks without a
                // whole-panel clean or a Content pass over coloured pixels.
                token = mono_quality_(rect.x, rect.y, rect.width, rect.height);
                break;
            case UpdateMode::color:
                token = color_(rect.x, rect.y, rect.width, rect.height); break;
            case UpdateMode::color_full:
                token = color_full_(0, 0, kDisplayWidth, kDisplayHeight); break;
            }
            if (token == 0) { error = "Quill rejected an update"; return false; }
            if (mode == UpdateMode::color_full) {
                if (applied_cleanup != nullptr)
                    *applied_cleanup = PanelCleanupMethod::color_full;
                const auto wait_begin = std::chrono::steady_clock::now();
                const int wait_result = wait_idle_();
                const auto wait_end = std::chrono::steady_clock::now();
                if (wait_result != 0) {
                    error = "Quill could not synchronize the complete refresh (" +
                            std::to_string(wait_result) + ")";
                    return false;
                }
                std::cerr << "quill: color-full synchronized elapsed_ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                 wait_end - wait_begin).count() << '\n';
                break;
            }
        }
        if (first_swap) {
            // A successful vendor submission is the first observable proof
            // that asynchronous waveform/PMIC setup is usable.
            log_startup_phase("waveform-ready");
            log_startup_phase("first-swap-complete");
            first_swap_complete_ = true;
        }
        return true;
    }
    void log_startup_phase(const char* phase) const {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startup_started_).count();
        std::cerr << "displayd-startup: phase=" << phase << " elapsed_ms=" << elapsed << '\n';
    }
    template <typename T> bool symbol(T& output, const char* name, std::string& error) {
        ::dlerror();
        output = reinterpret_cast<T>(::dlsym(handle_, name));
        const char* message = ::dlerror();
        if (message != nullptr) { error = std::string("missing Quill symbol ") + name + ": " + message; return false; }
        return true;
    }
    template <typename T> void optional_symbol(T& output, const char* name) {
        ::dlerror();
        output = reinterpret_cast<T>(::dlsym(handle_, name));
        static_cast<void>(::dlerror());
    }

    using int_fn = int (*)();
    using void_fn = void (*)();
    using buffer_fn = unsigned char* (*)();
    using swap_fn = unsigned long (*)(int, int, int, int);
    using swap_ex_fn = unsigned long (*)(int, int, int, int, int, int, int);
    std::string path_;
    void* handle_{};
    int_fn init_{};
    int_fn width_{};
    int_fn height_{};
    int_fn stride_{};
    int_fn format_{};
    buffer_fn buffer_{};
    swap_fn mono_fast_{};
    swap_fn mono_quality_{};
    swap_ex_fn mono_gray_{};
    swap_fn color_{};
    swap_fn color_full_{};
    int_fn ghost_available_{};
    int_fn ghost_bleach_now_{};
    int_fn disable_auto_pmode_{};
    int_fn wait_idle_{};
    void_fn process_events_{};
    BackendMetricSnapshot stats_{};
    ColorTransform transform_{};
    const bool retain_standby_base_{};
    std::mutex standby_base_mutex_;
    std::vector<std::byte> standby_base_;
    bool standby_base_frozen_{};
    bool standby_base_valid_{};
    std::chrono::steady_clock::time_point startup_started_;
    bool first_swap_complete_{};
};

// Qt and the proprietary framebuffer singleton are thread-affine. Display
// frames, predictive ink, and delayed refreshes originate on different host
// threads, so one owner thread is the only code which calls Quill. Lifecycle
// and predictive-ink operations retain synchronous dispatch semantics; live
// Android frames enter the bounded latest-frame mailbox and never wait for a
// waveform submission. The owner also drains Quill's Qt events while idle and
// after each operation.
class ThreadOwnedBackend final : public DisplayBackend {
public:
    explicit ThreadOwnedBackend(std::unique_ptr<DisplayBackend> backend,
                                std::chrono::milliseconds color_full_settle,
                                bool compact_latest_slots)
        : backend_(std::move(backend)), color_full_settle_(color_full_settle),
          compact_latest_slots_(compact_latest_slots),
          worker_([this] { run(); }) {}

    ~ThreadOwnedBackend() override {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            pending_latest_.reset();
        }
        changed_.notify_all();
        worker_.join();
    }

    bool initialize(std::string& error) override {
        return dispatch([](DisplayBackend& backend, std::string& task_error) {
            return backend.initialize(task_error);
        }, Priority::normal, error);
    }

    bool update(std::span<const std::byte> frame, std::span<const Rect> damage,
                PixelFormat format, UpdateMode mode, std::uint64_t sequence,
                std::string& error, const ColorAdjustment& adjustment,
                const PanelJobContext& context,
                PanelCleanupMethod* applied_cleanup_method) override {
        {
            std::lock_guard lock(mutex_);
            if (output_suppressed_) {
                if (applied_cleanup_method != nullptr)
                    *applied_cleanup_method = PanelCleanupMethod::none;
                return true;
            }
        }
        return dispatch([frame, damage, format, mode, sequence, adjustment,
                         context,
                         applied_cleanup_method](DisplayBackend& backend,
                                                  std::string& task_error) {
            return backend.update(frame, damage, format, mode, sequence, task_error,
                                  adjustment, context,
                                  applied_cleanup_method);
        }, Priority::normal, error);
    }

    bool refresh(std::span<const Rect> damage, UpdateMode mode,
                 std::uint64_t sequence, std::string& error) override {
        {
            std::lock_guard lock(mutex_);
            if (output_suppressed_) return true;
        }
        return dispatch([damage, mode, sequence](DisplayBackend& backend,
                                                std::string& task_error) {
            return backend.refresh(damage, mode, sequence, task_error);
        }, Priority::low, error);
    }

    bool present_standby_overlay(std::span<const std::byte> rgba_overlay,
                                 std::uint64_t sequence,
                                 std::string& error) override {
        Request request;
        request.action = [rgba_overlay, sequence](DisplayBackend& backend,
                                                  std::string& task_error) {
            return backend.present_standby_overlay(rgba_overlay, sequence,
                                                   task_error);
        };
        std::unique_lock lock(mutex_);
        if (stopping_) {
            error = "display backend owner is stopping";
            return false;
        }
        // Screen-off invalidates every replaceable Android frame and prior
        // cleanup obligation. Queue the overlay atomically at high priority,
        // so a black blanking frame cannot slip between cancellation and the
        // panel-authoritative composition.
        if (pending_latest_) {
            auto& pending = slots_[*pending_latest_];
            pending.overlay.clear();
            pending.terminal = false;
            pending_latest_.reset();
            ++latest_canceled_;
        }
        carried_damage_.clear();
        full_refresh_owed_ = false;
        full_refresh_automatic_ = false;
        full_refresh_context_ = {};
        ++full_refresh_intent_;
        high_priority_.push_back(&request);
        changed_.notify_all();
        completed_.wait(lock, [&] { return request.complete; });
        error = std::move(request.error);
        return request.result;
    }

    void set_standby_base_frozen(bool frozen) override {
        Request request;
        request.action = [frozen](DisplayBackend& backend, std::string&) {
            backend.set_standby_base_frozen(frozen);
            return true;
        };
        std::unique_lock lock(mutex_);
        if (stopping_) return;
        if (frozen && pending_latest_) {
            // The frozen base represents the last *completed* panel frame.
            // Work still in the replaceable mailbox has not reached glass and
            // must not overtake the snapshot. Carry its damage only in case a
            // quick screen-on cancels standby before the overlay resets the
            // differ; the next visible frame will then repair it.
            auto& pending = slots_[*pending_latest_];
            carried_damage_.insert(carried_damage_.end(),
                                   pending.damage.begin(), pending.damage.end());
            carried_damage_ = normalize_damage(carried_damage_);
            pending.overlay.clear();
            pending.terminal = false;
            pending_latest_.reset();
            ++latest_canceled_;
        }
        // High priority is an owner-thread barrier. An update already inside
        // Quill completes first, including all pixels it put on glass; no
        // queued Android update can begin before the complete buffer copy.
        high_priority_.push_back(&request);
        changed_.notify_all();
        completed_.wait(lock, [&] { return request.complete; });
    }

    bool ink(std::span<const InkEventWire> segments, std::string& error,
             const ColorAdjustment& adjustment,
             bool monochrome_output) override {
        {
            std::lock_guard lock(mutex_);
            if (output_suppressed_) return true;
        }
        return dispatch([segments, adjustment,
                         monochrome_output](DisplayBackend& backend,
                                             std::string& task_error) {
            return backend.ink(segments, task_error, adjustment,
                               monochrome_output);
        }, Priority::high, error);
    }

    bool finger_feedback(std::span<const std::byte> background, Rect damage,
                         PixelFormat format, std::int32_t center_x,
                         std::int32_t center_y, bool visible,
                         std::string& error,
                         const ColorAdjustment& adjustment,
                         bool monochrome_output) override {
        {
            std::lock_guard lock(mutex_);
            if (output_suppressed_) return true;
        }
        return dispatch([background, damage, format, center_x, center_y,
                         visible, adjustment,
                         monochrome_output](DisplayBackend& backend,
                                             std::string& task_error) {
            return backend.finger_feedback(background, damage, format,
                                           center_x, center_y, visible,
                                           task_error, adjustment,
                                           monochrome_output);
        }, Priority::high, error);
    }

    void set_monochrome_output(bool enabled) override {
        std::lock_guard lock(mutex_);
        monochrome_output_ = enabled;
        if (pending_latest_)
            slots_[*pending_latest_].context.monochrome_output = enabled;
        if (full_refresh_owed_)
            full_refresh_context_.monochrome_output = enabled;
        changed_.notify_all();
    }

    void set_output_suppressed(bool suppressed) override {
        std::lock_guard lock(mutex_);
        output_suppressed_ = suppressed;
        if (suppressed) {
            pending_latest_.reset();
            carried_damage_.clear();
            full_refresh_owed_ = false;
            full_refresh_automatic_ = false;
            full_refresh_context_ = {};
            ++full_refresh_intent_;
        }
        changed_.notify_all();
    }

    std::future<StartupPanelResult> release_startup_frame(
        std::span<const std::byte> frame, PixelFormat format,
        std::uint64_t sequence, const ColorAdjustment& adjustment,
        const PanelJobContext& context) override {
        auto request = std::make_unique<StartupRequest>();
        auto result = request->completion.get_future();
        const auto expected = static_cast<std::size_t>(
            packed_row_stride(kDisplayWidth, format)) * kDisplayHeight;
        std::lock_guard lock(mutex_);
        if (frame.size() != expected || !output_suppressed_ || stopping_ ||
            async_failed_ || startup_release_ || startup_release_active_) {
            request->completion.set_value(
                {false, 0, "startup release requires a suppressed, healthy, idle gate"});
            return result;
        }
        request->frame.assign(frame.begin(), frame.end());
        request->format = format;
        request->sequence = sequence;
        request->enqueued_ns = steady_now_ns();
        request->adjustment = adjustment;
        request->context = context;
        startup_release_ = std::move(request);
        // Atomically open admission behind the owned startup frame. This
        // prevents later clock/layout pixels from being lost while Quill is
        // busy, without letting a replaceable frame cancel the startup clean.
        output_suppressed_ = false;
        changed_.notify_all();
        return result;
    }

    bool enqueue_latest(std::span<const std::byte> frame,
                        std::span<const Rect> damage,
                        PixelFormat format, UpdateMode mode,
                        std::uint64_t sequence,
                        std::span<const InkEventWire> overlay,
                        bool terminal, bool automatic_full_refresh,
                        std::uint64_t interaction_generation,
                        std::string& error, bool* queued,
                        const ColorAdjustment& adjustment,
                        const PanelJobContext& context) override {
        if (queued != nullptr) *queued = false;
        const auto expected = static_cast<std::size_t>(
            packed_row_stride(kDisplayWidth, format)) * kDisplayHeight;
        if (frame.size() != expected) {
            error = "latest panel frame has the wrong size";
            return false;
        }
        auto normalized = mode == UpdateMode::ui_preserve_color
            ? coalesce_precise_damage_for_submission(damage)
            : normalize_damage(damage);
        if (normalized.empty()) {
            error = "latest panel frame has no visible damage";
            return false;
        }

        std::unique_lock lock(mutex_);
        if (output_suppressed_) return true;
        if (stopping_) {
            error = "display backend owner is stopping";
            return false;
        }
        if (async_failed_) {
            error = async_error_.empty() ? "asynchronous panel update failed"
                                         : async_error_;
            return false;
        }
        auto requested_context = context;
        requested_context.monochrome_output = monochrome_output_;
        if (mode == UpdateMode::color_full) {
            if (requested_context.cleanup_method == PanelCleanupMethod::none)
                requested_context.cleanup_method = PanelCleanupMethod::color_full;
            requested_context.reader_page_candidate = false;
        } else {
            requested_context.cleanup_method = PanelCleanupMethod::none;
        }
        std::uint64_t requested_full_intent = 0;
        if (mode == UpdateMode::color_full) {
            full_refresh_owed_ = true;
            requested_full_intent = ++full_refresh_intent_;
            full_refresh_automatic_ = automatic_full_refresh;
            full_refresh_context_ = requested_context;
        }
        // This check and begin_interaction() share mutex_. It closes the
        // admission-to-enqueue race by construction: either an old-generation
        // frame becomes pending first and begin_interaction() cancels it, or
        // the interaction publishes first and the old frame is absorbed here.
        // Reject old generations even after finger-up; a short completed drag
        // must not be followed by a late pre-drag snapshot.
        if (interaction_generation < interaction_generation_) {
            carried_damage_.insert(carried_damage_.end(), normalized.begin(),
                                   normalized.end());
            carried_damage_ = normalize_damage(carried_damage_);
            ++latest_canceled_;
            changed_.notify_all();
            return true;
        }

        std::size_t slot_index;
        std::vector<Rect> superseded_damage;
        bool preserve_terminal = false;
        UpdateMode superseded_mode = mode;
        bool superseded_full_automatic = false;
        std::uint64_t superseded_full_intent = 0;
        PanelJobContext superseded_context{};
        if (pending_latest_) {
            slot_index = *pending_latest_;
            superseded_damage = slots_[slot_index].damage;
            preserve_terminal = slots_[slot_index].terminal &&
                slots_[slot_index].interaction_generation == interaction_generation;
            superseded_mode = slots_[slot_index].mode;
            superseded_full_automatic = slots_[slot_index].automatic_full_refresh;
            superseded_full_intent = slots_[slot_index].full_refresh_intent;
            superseded_context = slots_[slot_index].context;
            ++latest_replaced_;
        } else {
            slot_index = active_latest_ && *active_latest_ == 0U ? 1U : 0U;
            pending_latest_ = slot_index;
        }

        auto& slot = slots_[slot_index];
        if (compact_latest_slots_) {
            const auto compact_size = static_cast<std::size_t>(kDisplayWidth) *
                                      kDisplayHeight * 2U;
            if (slot.frame.size() != compact_size) slot.frame.resize(compact_size);
            if (format == PixelFormat::rgb565) {
                std::memcpy(slot.frame.data(), frame.data(), compact_size);
            } else {
                const auto red_index = format == PixelFormat::rgba8888 ? 0U : 2U;
                const auto blue_index = format == PixelFormat::rgba8888 ? 2U : 0U;
                for (std::size_t pixel = 0;
                     pixel < static_cast<std::size_t>(kDisplayWidth) * kDisplayHeight;
                     ++pixel) {
                    const auto source = pixel * kBytesPerPixel;
                    const auto packed = pack_rgb565(
                        std::to_integer<std::uint8_t>(frame[source + red_index]),
                        std::to_integer<std::uint8_t>(frame[source + 1U]),
                        std::to_integer<std::uint8_t>(frame[source + blue_index]));
                    std::memcpy(slot.frame.data() + pixel * 2U, &packed,
                                sizeof(packed));
                }
            }
            slot.format = PixelFormat::rgb565;
        } else {
            if (slot.frame.size() != expected) slot.frame.resize(expected);
            std::memcpy(slot.frame.data(), frame.data(), expected);
            slot.format = format;
        }
        normalized.insert(normalized.end(), superseded_damage.begin(),
                          superseded_damage.end());
        normalized.insert(normalized.end(), carried_damage_.begin(),
                          carried_damage_.end());
        carried_damage_.clear();
        slot.damage = mode == UpdateMode::ui_preserve_color
            ? coalesce_precise_damage_for_submission(normalized)
            : normalize_damage(normalized);
        slot.mode = mode;
        slot.sequence = sequence;
        slot.enqueued_ns = steady_now_ns();
        // Quill has no cancellation ABI. Give a terminal/cosmetic job one
        // final, bounded commit window in the owner queue so a drag detected
        // concurrently with the deferred callback can invalidate it before
        // it becomes the non-preemptible active operation.
        slot.overlay.assign(overlay.begin(), overlay.end());
        slot.terminal = terminal || preserve_terminal;
        slot.context = requested_context;
        slot.interaction_generation = interaction_generation;
        slot.adjustment = sanitize_color_adjustment(adjustment);
        if (preserve_terminal && !terminal) slot.mode = superseded_mode;

        // A full refresh is a durable panel obligation, not a property of the
        // replaceable frame that happened to trigger it. Preserve it onto the
        // newest complete frame, or promote the next quiet/terminal frame when
        // an interaction canceled the original. Never inject a full waveform
        // into an active mono-fast motion stream; its exact terminal tail is
        // the safe promotion point.
        const bool incoming_full = mode == UpdateMode::color_full;
        const bool superseded_full = superseded_mode == UpdateMode::color_full;
        const bool active_covers_current_intent = active_latest_ &&
            slots_[*active_latest_].mode == UpdateMode::color_full &&
            slots_[*active_latest_].full_refresh_intent == full_refresh_intent_;
        const bool can_promote_owed = terminal ||
            (!interaction_active_ && slot.mode != UpdateMode::mono_fast);
        if (incoming_full) {
            slot.mode = UpdateMode::color_full;
            slot.full_refresh_intent = requested_full_intent;
            slot.automatic_full_refresh = automatic_full_refresh;
            slot.context = requested_context;
        } else if (superseded_full && !interaction_active_) {
            slot.mode = UpdateMode::color_full;
            slot.full_refresh_intent = superseded_full_intent;
            slot.automatic_full_refresh = superseded_full_automatic;
            slot.context = superseded_context;
        } else if (full_refresh_owed_ && !active_covers_current_intent &&
                   can_promote_owed) {
            slot.mode = UpdateMode::color_full;
            slot.full_refresh_intent = full_refresh_intent_;
            slot.automatic_full_refresh = full_refresh_automatic_;
            slot.context = full_refresh_context_;
        } else {
            slot.full_refresh_intent = 0;
            slot.automatic_full_refresh = false;
            // A small final follow-up which replaces a large page snapshot is
            // still the physical endpoint of that page. Conversely, two large
            // snapshots coalesced into one pending slot count once because only
            // the newest can reach Quill.
            slot.context.reader_page_candidate =
                slot.context.reader_page_candidate ||
                superseded_context.reader_page_candidate;
        }
        // Refresh intent/context may come from the superseded slot, but scene
        // identity always belongs to the newest immutable frame copied above.
        slot.context.scene_generation = requested_context.scene_generation;
        slot.context.scene_identity = requested_context.scene_identity;
        // Resolve this after full-intent promotion: a partial replacement may
        // inherit the preceding ordinary Color #6 full scene. The guard must
        // follow that final context, while terminal work retains its existing
        // 50-ms interaction-cancellation boundary.
        const std::uint64_t terminal_guard_ns = slot.terminal
            ? std::uint64_t{50'000'000} : std::uint64_t{0};
        const std::uint64_t replaceable_guard_ns =
            slot.mode == UpdateMode::color_full &&
                    slot.context.full_refresh_cause == FullRefreshCause::none
                ? slot.context.replaceable_guard_ns
                : 0ULL;
        const auto guard_ns = std::max(terminal_guard_ns,
                                       replaceable_guard_ns);
        const auto guard_room = std::numeric_limits<std::uint64_t>::max() -
                                slot.enqueued_ns;
        slot.not_before_ns = slot.enqueued_ns + std::min(guard_ns, guard_room);
        ++latest_enqueued_;
        if (queued != nullptr) *queued = true;
        changed_.notify_all();
        return true;
    }

    void begin_interaction(std::uint64_t generation) override {
        std::lock_guard lock(mutex_);
        interaction_generation_ = std::max(interaction_generation_, generation);
        interaction_active_ = true;
        if (pending_latest_ &&
            (slots_[*pending_latest_].terminal ||
             slots_[*pending_latest_].mode == UpdateMode::color_full ||
             slots_[*pending_latest_].interaction_generation < generation)) {
            auto& pending = slots_[*pending_latest_];
            carried_damage_.insert(carried_damage_.end(), pending.damage.begin(),
                                   pending.damage.end());
            carried_damage_ = normalize_damage(carried_damage_);
            pending.overlay.clear();
            pending.terminal = false;
            pending_latest_.reset();
            ++latest_canceled_;
        }
        changed_.notify_all();
    }

    void end_interaction(std::uint64_t generation) override {
        std::lock_guard lock(mutex_);
        if (generation == interaction_generation_) interaction_active_ = false;
        changed_.notify_all();
    }

    std::vector<Rect> cancel_pending_latest() override {
        std::lock_guard lock(mutex_);
        // begin_interaction() may already have canceled the guarded terminal
        // before frame admission gets here. Return that carried damage too so
        // MotionMode can put it back into the resumed session's quality union;
        // leaving it only in the mailbox would repair pixels on glass but lose
        // their terminal requalification debt.
        auto damage = std::move(carried_damage_);
        carried_damage_.clear();
        if (pending_latest_) {
            auto& pending = slots_[*pending_latest_];
            damage.insert(damage.end(), pending.damage.begin(), pending.damage.end());
            pending.overlay.clear();
            pending.terminal = false;
            pending_latest_.reset();
        }
        damage = normalize_damage(damage);
        changed_.notify_all();
        return damage;
    }

    std::vector<Rect> cancel_pending_refresh(FullRefreshCause cause) override {
        std::lock_guard lock(mutex_);
        std::vector<Rect> damage;
        bool canceled_pending = false;
        bool revoked_owed = false;
        if (pending_latest_) {
            auto& pending = slots_[*pending_latest_];
            if (pending.mode == UpdateMode::color_full &&
                pending.context.full_refresh_cause == cause) {
                damage = pending.damage;
                pending.overlay.clear();
                pending.terminal = false;
                pending_latest_.reset();
                ++latest_canceled_;
                canceled_pending = true;
            }
        }
        const bool matching_active = active_latest_ &&
            slots_[*active_latest_].mode == UpdateMode::color_full &&
            slots_[*active_latest_].context.full_refresh_cause == cause &&
            slots_[*active_latest_].full_refresh_intent == full_refresh_intent_;
        // An interaction may already have removed the pending frame while
        // leaving its durable intent owed. Lifecycle/method changes must be
        // able to revoke that unstarted intent too; an executing operation is
        // deliberately non-preemptible and completes under its original
        // method.
        if (!matching_active && full_refresh_owed_ &&
            full_refresh_context_.full_refresh_cause == cause) {
            full_refresh_owed_ = false;
            full_refresh_automatic_ = false;
            full_refresh_context_ = {};
            ++full_refresh_intent_;
            revoked_owed = true;
        }
        damage = normalize_damage(damage);
        if (canceled_pending || revoked_owed) changed_.notify_all();
        return damage;
    }

    PanelQueueSnapshot panel_queue() const override {
        std::lock_guard lock(mutex_);
        return {active_latest_.has_value(), pending_latest_.has_value(),
                async_failed_, latest_enqueued_, latest_replaced_,
                latest_completed_, latest_canceled_,
                active_latest_ ? slots_[*active_latest_].sequence : 0,
                pending_latest_ ? slots_[*pending_latest_].sequence : 0,
                latest_completed_sequence_, latest_wait_ns_, latest_wait_max_ns_,
                latest_execution_ns_, latest_execution_max_ns_,
                interaction_generation_, interaction_active_,
                active_latest_ ? slots_[*active_latest_].terminal : false,
                pending_latest_ ? slots_[*pending_latest_].terminal : false,
                full_refresh_owed_,
                latest_mono_fast_pixels_,
                active_latest_ ? slots_[*active_latest_].context.scene_generation : 0,
                pending_latest_ ? slots_[*pending_latest_].context.scene_generation : 0,
                latest_completed_scene_generation_,
                active_latest_ ? slots_[*active_latest_].context.scene_identity : 0,
                pending_latest_ ? slots_[*pending_latest_].context.scene_identity : 0,
                latest_completed_scene_identity_,
                active_latest_ ? slots_[*active_latest_].mode : UpdateMode::mono_fast,
                pending_latest_ ? slots_[*pending_latest_].mode : UpdateMode::mono_fast,
                active_latest_
                    ? slots_[*active_latest_].context.full_refresh_cause
                    : FullRefreshCause::none,
                pending_latest_
                    ? slots_[*pending_latest_].context.full_refresh_cause
                    : FullRefreshCause::none,
                full_refresh_owed_
                    ? full_refresh_context_.full_refresh_cause
                    : FullRefreshCause::none};
    }

    std::vector<PanelCompletion> take_panel_completions() override {
        std::lock_guard lock(mutex_);
        std::vector<PanelCompletion> result;
        result.reserve(panel_completions_.size());
        while (!panel_completions_.empty()) {
            result.push_back(panel_completions_.front());
            panel_completions_.pop_front();
        }
        return result;
    }

    bool take_async_error(std::string& error) override {
        std::lock_guard lock(mutex_);
        if (!async_failed_ || async_error_reported_) return false;
        error = async_error_;
        async_error_reported_ = true;
        return true;
    }

    BackendMetricSnapshot stats() override {
        BackendMetricSnapshot result;
        std::string ignored;
        static_cast<void>(dispatch([&result](DisplayBackend& backend, std::string&) {
            result = backend.stats();
            return true;
        }, Priority::low, ignored));
        return result;
    }

private:
    enum class Priority { high, normal, low };
    using Action = std::function<bool(DisplayBackend&, std::string&)>;
    struct Request {
        Action action;
        std::string error;
        bool result{};
        bool complete{};
    };
    struct StartupRequest {
        std::vector<std::byte> frame;
        PixelFormat format{PixelFormat::xrgb8888};
        std::uint64_t sequence{};
        std::uint64_t enqueued_ns{};
        ColorAdjustment adjustment{};
        PanelJobContext context{};
        std::promise<StartupPanelResult> completion;
    };
    struct LatestSlot {
        std::vector<std::byte> frame;
        std::vector<Rect> damage;
        std::vector<InkEventWire> overlay;
        PixelFormat format{PixelFormat::xrgb8888};
        UpdateMode mode{UpdateMode::mono_fast};
        std::uint64_t sequence{};
        std::uint64_t enqueued_ns{};
        std::uint64_t not_before_ns{};
        std::uint64_t interaction_generation{};
        bool terminal{};
        bool automatic_full_refresh{};
        PanelJobContext context{};
        std::uint64_t full_refresh_intent{};
        ColorAdjustment adjustment{};
    };

    bool dispatch(Action action, Priority priority, std::string& error) {
        Request request;
        request.action = std::move(action);
        std::unique_lock lock(mutex_);
        if (stopping_) {
            error = "display backend owner is stopping";
            return false;
        }
        switch (priority) {
        case Priority::high: high_priority_.push_back(&request); break;
        case Priority::normal: normal_priority_.push_back(&request); break;
        case Priority::low: low_priority_.push_back(&request); break;
        }
        changed_.notify_all();
        completed_.wait(lock, [&] { return request.complete; });
        error = std::move(request.error);
        return request.result;
    }

    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            const auto empty = [&] {
                return high_priority_.empty() && normal_priority_.empty() &&
                       low_priority_.empty() && !pending_latest_ && !startup_release_;
            };
            if (empty() && !stopping_) {
                if (changed_.wait_for(lock, std::chrono::milliseconds(25)) ==
                    std::cv_status::timeout) {
                    lock.unlock();
                    backend_->pump();
                    lock.lock();
                }
                continue;
            }
            if (empty() && stopping_) break;
            if (startup_release_) {
                auto release = std::move(startup_release_);
                startup_release_active_ = true;
                lock.unlock();
                const std::vector<Rect> whole{
                    {0, 0, static_cast<std::int32_t>(kDisplayWidth),
                     static_cast<std::int32_t>(kDisplayHeight)}};
                StartupPanelResult result;
                result.success = backend_->update(
                    release->frame, whole, release->format, UpdateMode::color_full,
                    release->sequence, result.error, release->adjustment,
                    release->context);
                backend_->pump();
                result.completed_ns = steady_now_ns();
                lock.lock();
                startup_release_active_ = false;
                if (!result.success) {
                    // Never let queued partials escape after a failed loading
                    // frame replacement. The gate will request a fresh exact
                    // scene and may retry, but must not publish UI readiness.
                    output_suppressed_ = true;
                    pending_latest_.reset();
                    carried_damage_.clear();
                    full_refresh_owed_ = false;
                    full_refresh_automatic_ = false;
                    full_refresh_context_ = {};
                    ++full_refresh_intent_;
                } else {
                    // Report in the same owner order as subsequent live
                    // frames: paying startup debt later on the broker thread
                    // could otherwise erase debt from a newer partial update.
                    PanelCompletion completion;
                    completion.sequence = release->sequence;
                    completion.enqueued_ns = release->enqueued_ns;
                    completion.mode = UpdateMode::color_full;
                    completion.changed_pixels =
                        static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight;
                    completion.completed_ns = result.completed_ns;
                    completion.monochrome_output = release->context.monochrome_output;
                    completion.full_refresh_cause = release->context.full_refresh_cause;
                    completion.requested_cleanup_method = PanelCleanupMethod::color_full;
                    completion.applied_cleanup_method = PanelCleanupMethod::color_full;
                    completion.content_pixels = completion.changed_pixels;
                    completion.mono_fast_pixels = latest_mono_fast_pixels_;
                    completion.damage = whole;
                    panel_completions_.push_back(std::move(completion));
                }
                release->completion.set_value(std::move(result));
                completed_.notify_all();
                continue;
            }
            Request* request = nullptr;
            std::optional<std::size_t> latest;
            if (!high_priority_.empty()) {
                request = high_priority_.front();
                high_priority_.pop_front();
            } else if (pending_latest_) {
                auto& candidate = slots_[*pending_latest_];
                if ((candidate.terminal || candidate.mode == UpdateMode::color_full) &&
                    (interaction_active_ ||
                     candidate.interaction_generation != interaction_generation_)) {
                    carried_damage_.insert(carried_damage_.end(),
                                           candidate.damage.begin(), candidate.damage.end());
                    carried_damage_ = normalize_damage(carried_damage_);
                    candidate.overlay.clear();
                    candidate.terminal = false;
                    pending_latest_.reset();
                    ++latest_canceled_;
                    continue;
                }
                const auto now_ns = steady_now_ns();
                if (now_ns < candidate.not_before_ns) {
                    const auto remaining = candidate.not_before_ns - now_ns;
                    const auto wait_ns = std::min<std::uint64_t>(
                        remaining, 25'000'000ULL);
                    if (changed_.wait_for(lock, std::chrono::nanoseconds(wait_ns)) ==
                        std::cv_status::timeout) {
                        lock.unlock();
                        backend_->pump();
                        lock.lock();
                    }
                    continue;
                }
                latest = pending_latest_;
                active_latest_ = latest;
                pending_latest_.reset();
            } else if (!normal_priority_.empty()) {
                request = normal_priority_.front();
                normal_priority_.pop_front();
            } else {
                request = low_priority_.front();
                low_priority_.pop_front();
            }
            if (latest) {
                auto& slot = slots_[*latest];
                // A policy switch can overtake a job already in the mailbox.
                // Resolve the pixel contract at the last cancellable boundary,
                // immediately before the immutable slot reaches Quill.
                slot.context.monochrome_output = monochrome_output_;
                const auto started_ns = steady_now_ns();
                latest_wait_ns_ = started_ns >= slot.enqueued_ns
                    ? started_ns - slot.enqueued_ns : 0;
                latest_wait_max_ns_ = std::max(latest_wait_max_ns_, latest_wait_ns_);
                lock.unlock();
                std::string task_error;
                const std::array<Rect, 1> whole_panel{{
                    {0, 0, static_cast<std::int32_t>(kDisplayWidth),
                     static_cast<std::int32_t>(kDisplayHeight)}}};
                const std::span<const Rect> submitted_damage =
                    slot.mode == UpdateMode::color_full
                        ? std::span<const Rect>(whole_panel)
                        : std::span<const Rect>(slot.damage);
                PanelCleanupMethod applied_cleanup_method =
                    PanelCleanupMethod::none;
                bool result = backend_->update(slot.frame, submitted_damage, slot.format,
                                               slot.mode, slot.sequence, task_error,
                                               slot.adjustment, slot.context,
                                               &applied_cleanup_method);
                const auto completed_mono_fast_pixels =
                    result && slot.mode == UpdateMode::mono_fast
                        ? damage_area(slot.damage) : 0;
                // Quill's semantic color-full call now waits on the vendor
                // Swtcon queue, which is the real completion boundary. Retain a
                // short configurable owner guard for the handoff between that
                // completion and the next queued operation; it is not a guessed
                // waveform duration. Producers remain non-blocking and coalesce
                // into the one pending slot throughout.
                if (result && applied_cleanup_method != PanelCleanupMethod::none &&
                    color_full_settle_.count() > 0) {
                    const auto settle_deadline = std::chrono::steady_clock::now() +
                                                 color_full_settle_;
                    while (std::chrono::steady_clock::now() < settle_deadline) {
                        backend_->pump();
                        const auto remaining = settle_deadline -
                                               std::chrono::steady_clock::now();
                        if (remaining <= std::chrono::steady_clock::duration::zero())
                            break;
                        std::this_thread::sleep_for(std::min(
                            std::chrono::duration_cast<std::chrono::milliseconds>(remaining),
                            std::chrono::milliseconds(25)));
                    }
                }
                if (result && !slot.overlay.empty())
                    result = backend_->ink(slot.overlay, task_error,
                                           slot.adjustment,
                                           slot.context.monochrome_output);
                backend_->pump();
                const auto completed_ns = steady_now_ns();
                lock.lock();
                latest_mono_fast_pixels_ += completed_mono_fast_pixels;
                active_latest_.reset();
                ++latest_completed_;
                latest_completed_sequence_ = slot.sequence;
                latest_execution_ns_ = completed_ns >= started_ns
                    ? completed_ns - started_ns : 0;
                latest_execution_max_ns_ =
                    std::max(latest_execution_max_ns_, latest_execution_ns_);
                if (result) {
                    latest_completed_scene_generation_ =
                        slot.context.scene_generation;
                    latest_completed_scene_identity_ = slot.context.scene_identity;
                    const auto changed_pixels = damage_area(slot.damage);
                    const auto content_pixels =
                        slot.context.content_bottom > slot.context.content_top
                        ? damage_area_in_content_band(
                              slot.damage, slot.context.content_top,
                              slot.context.content_bottom)
                        : changed_pixels;
                    panel_completions_.push_back({
                        slot.sequence, slot.enqueued_ns, slot.mode,
                        changed_pixels, completed_ns,
                        slot.automatic_full_refresh,
                        slot.context.status_bar_only,
                        slot.context.monochrome_output,
                        slot.context.full_refresh_cause,
                        slot.context.cleanup_method,
                        applied_cleanup_method,
                        content_pixels,
                        changed_pixels >= content_pixels
                            ? changed_pixels - content_pixels : 0,
                        slot.context.reader_page_candidate,
                        slot.context.reader_interaction_generation,
                        latest_mono_fast_pixels_,
                        slot.context.scene_generation,
                        slot.context.scene_identity,
                        slot.damage});
                    if (slot.mode == UpdateMode::color_full &&
                        slot.full_refresh_intent == full_refresh_intent_) {
                        full_refresh_owed_ = false;
                        full_refresh_context_ = {};
                    }
                }
                if (!result && !async_failed_) {
                    async_failed_ = true;
                    async_error_ = task_error.empty()
                        ? "asynchronous panel update failed" : std::move(task_error);
                }
                completed_.notify_all();
                continue;
            }
            lock.unlock();
            request->result = request->action(*backend_, request->error);
            backend_->pump();
            lock.lock();
            request->complete = true;
            completed_.notify_all();
        }
        lock.unlock();
        backend_.reset();
    }

    std::unique_ptr<DisplayBackend> backend_;
    std::chrono::milliseconds color_full_settle_{};
    bool compact_latest_slots_{};
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::condition_variable completed_;
    std::deque<Request*> high_priority_;
    std::deque<Request*> normal_priority_;
    std::deque<Request*> low_priority_;
    std::unique_ptr<StartupRequest> startup_release_;
    bool startup_release_active_{};
    std::array<LatestSlot, 2> slots_;
    std::optional<std::size_t> active_latest_;
    std::optional<std::size_t> pending_latest_;
    std::uint64_t latest_enqueued_{};
    std::uint64_t latest_replaced_{};
    std::uint64_t latest_completed_{};
    std::uint64_t latest_canceled_{};
    std::uint64_t latest_completed_sequence_{};
    std::uint64_t latest_wait_ns_{};
    std::uint64_t latest_wait_max_ns_{};
    std::uint64_t latest_execution_ns_{};
    std::uint64_t latest_execution_max_ns_{};
    std::uint64_t latest_mono_fast_pixels_{};
    std::uint64_t latest_completed_scene_generation_{};
    std::uint64_t latest_completed_scene_identity_{};
    std::deque<PanelCompletion> panel_completions_;
    std::uint64_t full_refresh_intent_{};
    bool full_refresh_owed_{};
    bool full_refresh_automatic_{};
    PanelJobContext full_refresh_context_{};
    bool monochrome_output_{};
    bool output_suppressed_{};
    std::uint64_t interaction_generation_{};
    bool interaction_active_{};
    std::vector<Rect> carried_damage_;
    bool async_failed_{};
    bool async_error_reported_{};
    std::string async_error_;
    bool stopping_{};
    std::thread worker_;
};

} // namespace

std::unique_ptr<DisplayBackend> make_simulator_backend(const std::string& output_directory,
                                                       bool write_frames,
                                                       bool retain_standby_base) {
    const char* compact = std::getenv("RM_DISPLAYD_COMPACT_PANEL_SLOTS");
    const bool compact_slots = compact == nullptr || (compact[0] != '0' &&
        std::strcmp(compact, "false") != 0 && std::strcmp(compact, "off") != 0);
    return make_thread_owned_backend(
        std::make_unique<SimulatorBackend>(output_directory, write_frames,
                                           retain_standby_base),
        std::chrono::milliseconds{0}, compact_slots);
}

std::unique_ptr<DisplayBackend> make_quill_backend(
    const std::string& library_path, std::chrono::milliseconds color_full_settle) {
    const char* compact = std::getenv("RM_DISPLAYD_COMPACT_PANEL_SLOTS");
    const bool compact_slots = compact == nullptr || (compact[0] != '0' &&
        std::strcmp(compact, "false") != 0 && std::strcmp(compact, "off") != 0);
    return make_thread_owned_backend(
                                     std::make_unique<QuillBackend>(
                                         library_path,
                                         kRequiresFrozenStandbyBase),
                                     color_full_settle, compact_slots);
}

std::unique_ptr<DisplayBackend> make_thread_owned_backend(
    std::unique_ptr<DisplayBackend> backend,
    std::chrono::milliseconds color_full_settle,
    bool compact_latest_slots) {
    return std::make_unique<ThreadOwnedBackend>(std::move(backend), color_full_settle,
                                                compact_latest_slots);
}
} // namespace rm::android
