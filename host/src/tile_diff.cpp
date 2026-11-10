// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/tile_diff.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace rm::android {
namespace {

[[nodiscard]] constexpr PixelFormat canonical_source_format(
    PixelFormat format) noexcept {
    return format == PixelFormat::rgb565 ? PixelFormat::xrgb8888 : format;
}

// Expand only the visible span that the current differ lane is about to read.
// This keeps RGB565 compressed through transport and coalescing without
// retaining a second full-screen 32-bit source beside the canonical frame.
inline void expand_rgb565_row(std::byte* destination, const std::byte* source,
                              std::size_t pixels,
                              PixelFormat destination_format) noexcept {
    for (std::size_t x = 0; x < pixels; ++x) {
        std::uint16_t packed = 0;
        std::memcpy(&packed, source + x * 2U, sizeof(packed));
        std::uint32_t word = expand_rgb565(packed);
        if (destination_format == PixelFormat::rgba8888) {
            word = ((word & 0x000000ffU) << 16) | (word & 0x0000ff00U) |
                   ((word >> 16) & 0x000000ffU) | 0xff000000U;
        }
        std::memcpy(destination + x * kBytesPerPixel, &word, sizeof(word));
    }
}

// The two supported 32-bit formats differ only in the position of red and
// blue; byte three is alpha for RGBA and unused for XRGB. Rewrite one row span
// into the other order with an opaque byte three, one word per pixel.
inline void convert_row(std::byte* destination, const std::byte* source,
                        std::size_t bytes) noexcept {
    for (std::size_t offset = 0; offset + kBytesPerPixel <= bytes;
         offset += kBytesPerPixel) {
        std::uint32_t word = 0;
        std::memcpy(&word, source + offset, sizeof(word));
        const std::uint32_t converted =
            ((word & 0x000000ffU) << 16) | (word & 0x0000ff00U) |
            ((word >> 16) & 0x000000ffU) | 0xff000000U;
        std::memcpy(destination + offset, &converted, sizeof(converted));
    }
}

// True when any panel-visible channel differs. Byte three is masked out so an
// alpha/X-only difference between producer paths can never become damage. The
// reduction has no early exit, which keeps it a straight vectorisable stream;
// callers bound the span (a 64-byte block or one tile chunk).
[[nodiscard]] inline bool rgb_span_differs(const std::byte* left,
                                           const std::byte* right,
                                           std::size_t bytes) noexcept {
    constexpr std::uint64_t kPairMask = 0x00ffffff00ffffffULL;
    std::uint64_t accumulated = 0;
    std::size_t offset = 0;
    for (; offset + sizeof(std::uint64_t) <= bytes; offset += sizeof(std::uint64_t)) {
        std::uint64_t x = 0;
        std::uint64_t y = 0;
        std::memcpy(&x, left + offset, sizeof(x));
        std::memcpy(&y, right + offset, sizeof(y));
        accumulated |= (x ^ y) & kPairMask;
    }
    if (offset + sizeof(std::uint32_t) <= bytes) {
        std::uint32_t x = 0;
        std::uint32_t y = 0;
        std::memcpy(&x, left + offset, sizeof(x));
        std::memcpy(&y, right + offset, sizeof(y));
        accumulated |= (x ^ y) & 0x00ffffffU;
    }
    return accumulated != 0;
}

// Byte offset of the first pixel whose visible channels differ, or `bytes`
// when the spans are equal. Blocks are compared as a stream first so equal
// prefixes cost the same as one memcmp.
[[nodiscard]] inline std::size_t first_rgb_mismatch(const std::byte* left,
                                                    const std::byte* right,
                                                    std::size_t bytes) noexcept {
    constexpr std::size_t kBlock = 64;
    std::size_t offset = 0;
    while (offset < bytes) {
        const auto step = std::min(kBlock, bytes - offset);
        if (rgb_span_differs(left + offset, right + offset, step)) {
            for (std::size_t pixel = offset; pixel + kBytesPerPixel <= offset + step;
                 pixel += kBytesPerPixel) {
                std::uint32_t x = 0;
                std::uint32_t y = 0;
                std::memcpy(&x, left + pixel, sizeof(x));
                std::memcpy(&y, right + pixel, sizeof(y));
                if (((x ^ y) & 0x00ffffffU) != 0) return pixel;
            }
            return offset;
        }
        offset += step;
    }
    return bytes;
}

} // namespace

TileDiffer::TileDiffer(std::uint32_t width, std::uint32_t height, std::uint32_t stride,
                       std::uint32_t tile_size)
    : width_(width), height_(height), stride_(stride), tile_size_(tile_size),
      columns_((width + tile_size - 1) / tile_size), rows_((height + tile_size - 1) / tile_size),
      previous_frame_(static_cast<std::size_t>(stride) * height),
      candidate_tiles_(static_cast<std::size_t>(columns_) * rows_),
      changed_tiles_(static_cast<std::size_t>(columns_) * rows_),
      tile_has_color_(static_cast<std::size_t>(columns_) * rows_),
      ignored_byte_history_(static_cast<std::size_t>(width) * height),
      full_scene_row_hashes_(height),
      full_scene_row_changed_pixels_(height),
      full_scene_changed_tile_bounds_(static_cast<std::size_t>(columns_) * rows_),
      full_scene_change_mask_stride_((width + 7U) / 8U),
      full_scene_change_mask_(static_cast<std::size_t>(
          full_scene_change_mask_stride_) * height),
      scratch_row_(static_cast<std::size_t>(width) * kBytesPerPixel) {
    if (width == 0 || height == 0 || tile_size == 0 || stride < width * kBytesPerPixel)
        throw std::invalid_argument("invalid tile differ geometry");
    row_runs_.reserve(static_cast<std::size_t>(columns_) * rows_);
}

void TileDiffer::set_scan_lanes(std::uint32_t lanes) noexcept {
    scan_lanes_ = std::clamp<std::uint32_t>(lanes, 1, 4);
    lane_scratch_.resize(scan_lanes_ > 1 ? scan_lanes_ - 1 : 0);
    for (auto& scratch : lane_scratch_)
        scratch.resize(static_cast<std::size_t>(width_) * kBytesPerPixel);
}

void TileDiffer::classify_tile(std::uint32_t tile_x, std::uint32_t tile_y) {
    const auto left = tile_x * tile_size_;
    const auto top = tile_y * tile_size_;
    const auto right = std::min(width_, left + tile_size_);
    const auto bottom = std::min(height_, top + tile_size_);
    const auto row_bytes = static_cast<std::size_t>(right - left) * kBytesPerPixel;
    bool has_color = false;
    for (std::uint32_t y = top; y < bottom; ++y) {
        const auto cached_begin = static_cast<std::size_t>(y) * stride_ +
                                  left * kBytesPerPixel;
        // Colour classification only reads the canonical host copy, never the
        // guest DMA-BUF. One 32-bit load per pixel; the pixel is greyscale iff
        // its two low byte-XORs are zero (B^G and G^R), for either byte order.
        std::uint32_t word = 0;
        for (std::size_t offset = cached_begin; offset < cached_begin + row_bytes;
             offset += kBytesPerPixel) {
            std::memcpy(&word, previous_frame_.data() + offset, sizeof(word));
            if (((word ^ (word >> 8)) & 0x00FFFFU) != 0) {
                has_color = true;
                break;
            }
        }
        if (has_color) break;
    }
    // The bit reflects the tile's new content outright: a tile that used to
    // show colour and now shows greyscale clears, so a later region query
    // does not request a colour waveform for content that no longer needs it.
    tile_has_color_[static_cast<std::size_t>(tile_y) * columns_ + tile_x] =
        static_cast<std::uint8_t>(has_color);
    if (has_color) changed_content_has_color_ = true;
}

void TileDiffer::remember_tile(std::span<const std::byte> frame,
                               std::uint32_t source_stride,
                               PixelFormat source_format,
                               std::uint32_t tile_x, std::uint32_t tile_y,
                               std::uint32_t row_top, std::uint32_t row_bottom) {
    const auto left = tile_x * tile_size_;
    const auto top = std::max(tile_y * tile_size_, row_top);
    const auto right = std::min(width_, left + tile_size_);
    const auto bottom = std::min({height_, (tile_y + 1) * tile_size_, row_bottom});
    const auto pixels = static_cast<std::size_t>(right - left);
    const auto row_bytes = pixels * kBytesPerPixel;
    const auto source_bpp = bytes_per_pixel(source_format);
    const auto normalized_format = canonical_source_format(source_format);
    const bool convert = canonical_format_ && normalized_format != *canonical_format_;
    for (std::uint32_t y = top; y < bottom; ++y) {
        const auto source_begin = static_cast<std::size_t>(y) * source_stride +
                                  left * source_bpp;
        const auto cached_begin = static_cast<std::size_t>(y) * stride_ +
                                  left * kBytesPerPixel;
        if (source_format == PixelFormat::rgb565) {
            expand_rgb565_row(previous_frame_.data() + cached_begin,
                              frame.data() + source_begin, pixels,
                              canonical_format_.value_or(PixelFormat::xrgb8888));
        } else if (convert) {
            convert_row(previous_frame_.data() + cached_begin,
                        frame.data() + source_begin, row_bytes);
        } else {
            std::memcpy(previous_frame_.data() + cached_begin,
                        frame.data() + source_begin, row_bytes);
        }
    }
    classify_tile(tile_x, tile_y);
}

bool TileDiffer::content_has_color(std::span<const Rect> rects) const noexcept {
    if (!initialized_) return false;
    for (const auto& candidate : rects) {
        const auto rect = candidate.clipped(static_cast<std::int32_t>(width_),
                                            static_cast<std::int32_t>(height_));
        if (rect.empty()) continue;
        const auto first_x = static_cast<std::uint32_t>(rect.x) / tile_size_;
        const auto first_y = static_cast<std::uint32_t>(rect.y) / tile_size_;
        const auto last_x = static_cast<std::uint32_t>(rect.x + rect.width - 1) / tile_size_;
        const auto last_y = static_cast<std::uint32_t>(rect.y + rect.height - 1) / tile_size_;
        for (auto y = first_y; y <= last_y; ++y)
            for (auto x = first_x; x <= last_x; ++x)
                if (tile_has_color_[static_cast<std::size_t>(y) * columns_ + x]) return true;
    }
    return false;
}

void TileDiffer::reclassify(std::span<const Rect> rects) noexcept {
    if (!initialized_) return;
    changed_content_has_color_ = false;
    std::fill(candidate_tiles_.begin(), candidate_tiles_.end(), 0);
    for (const auto& candidate : rects) {
        const auto rect = candidate.clipped(static_cast<std::int32_t>(width_),
                                            static_cast<std::int32_t>(height_));
        if (rect.empty()) continue;
        const auto first_x = static_cast<std::uint32_t>(rect.x) / tile_size_;
        const auto first_y = static_cast<std::uint32_t>(rect.y) / tile_size_;
        const auto last_x = static_cast<std::uint32_t>(rect.x + rect.width - 1) / tile_size_;
        const auto last_y = static_cast<std::uint32_t>(rect.y + rect.height - 1) / tile_size_;
        for (auto y = first_y; y <= last_y; ++y)
            for (auto x = first_x; x <= last_x; ++x)
                candidate_tiles_[static_cast<std::size_t>(y) * columns_ + x] = 1;
    }
    for (std::uint32_t y = 0; y < rows_; ++y)
        for (std::uint32_t x = 0; x < columns_; ++x)
            if (candidate_tiles_[static_cast<std::size_t>(y) * columns_ + x])
                classify_tile(x, y);
}

std::vector<Rect> TileDiffer::accept_damage(
    std::span<const std::byte> frame, std::span<const Rect> hinted_damage,
    std::uint32_t source_stride, PixelFormat source_format) {
    if (!initialized_ || hinted_damage.empty())
        return changed(frame, hinted_damage, source_stride, 0, -1, source_format);
    const auto source_bpp = bytes_per_pixel(source_format);
    if (source_stride == 0) source_stride = width_ * source_bpp;
    if (source_stride < width_ * source_bpp)
        throw std::invalid_argument("source stride is smaller than the visible row");
    const auto required = static_cast<std::size_t>(source_stride) * height_;
    if (frame.size() < required)
        throw std::invalid_argument("frame is smaller than its geometry");

    auto damage = normalize_damage(hinted_damage,
                                   static_cast<std::int32_t>(width_),
                                   static_cast<std::int32_t>(height_));
    changed_content_has_color_ = false;
    const auto normalized_format = canonical_source_format(source_format);
    const bool convert = canonical_format_ && normalized_format != *canonical_format_;
    if (convert) ++format_conversions_;
    for (const auto& rect : damage) {
        const auto row_bytes = static_cast<std::size_t>(rect.width) * kBytesPerPixel;
        for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
            const auto source = static_cast<std::size_t>(y) * source_stride +
                                static_cast<std::size_t>(rect.x) * source_bpp;
            const auto destination = static_cast<std::size_t>(y) * stride_ +
                                     static_cast<std::size_t>(rect.x) * kBytesPerPixel;
            if (source_format == PixelFormat::rgb565) {
                expand_rgb565_row(previous_frame_.data() + destination,
                                  frame.data() + source,
                                  static_cast<std::size_t>(rect.width),
                                  canonical_format_.value_or(PixelFormat::xrgb8888));
            } else if (convert) {
                convert_row(previous_frame_.data() + destination,
                            frame.data() + source, row_bytes);
            } else {
                std::memcpy(previous_frame_.data() + destination,
                            frame.data() + source, row_bytes);
            }
        }
    }
    exact_ = damage_area(damage, static_cast<std::int32_t>(width_),
                         static_cast<std::int32_t>(height_)) >=
             static_cast<std::uint64_t>(width_) * height_;
    return damage;
}

std::vector<Rect> TileDiffer::accept_full_frame(
    std::span<const std::byte> frame, std::uint32_t source_stride,
    PixelFormat source_format) {
    const auto source_bpp = bytes_per_pixel(source_format);
    if (source_stride == 0) source_stride = width_ * source_bpp;
    if (source_stride < width_ * source_bpp)
        throw std::invalid_argument("source stride is smaller than the visible row");
    const auto required = static_cast<std::size_t>(source_stride) * height_;
    if (frame.size() < required)
        throw std::invalid_argument("frame is smaller than its geometry");

    // Color #6 keeps its established semantics for a byte-order change: the
    // canonical is dropped and this frame is a first frame, exactly what the
    // former displayd-side reset produced. Its client target never changes
    // order in practice, so this is a guard rather than a path.
    const auto normalized_format = canonical_source_format(source_format);
    if (initialized_ && canonical_format_ && normalized_format != *canonical_format_)
        reset();
    const bool had_frame = initialized_;
    if (!had_frame) canonical_format_ = normalized_format;
    struct LaneDelta {
        std::uint64_t rgb_changed_pixels{};
        std::uint64_t ignored_byte_changed_pixels{};
        std::uint8_t maximum_rgb_delta{};
        bool changed_target_has_color{};
        std::uint32_t left{};
        std::uint32_t top{};
        std::uint32_t right{};
        std::uint32_t bottom{};
        bool has_bounds{};
    };
    std::array<LaneDelta, 4> lane_delta{};
    changed_content_has_color_ = false;
    // Unlike the returned damage (deliberately whole-panel for Color #6),
    // these bits describe only RGB pixels that actually changed. Displayd
    // uses them solely to decide whether an activity-scoped settled endpoint
    // was touched; panel rendering remains an unconditional complete frame.
    std::fill(changed_tiles_.begin(), changed_tiles_.end(), 0);
    std::fill(full_scene_changed_tile_bounds_.begin(),
              full_scene_changed_tile_bounds_.end(), Rect{});
    std::fill(full_scene_change_mask_.begin(),
              full_scene_change_mask_.end(), 0);
    const auto visible_bytes = static_cast<std::uint64_t>(width_) * height_ *
                               kBytesPerPixel;
    constexpr std::uint64_t kParallelScanMinimumBytes = 1U << 20;
    const auto lanes = visible_bytes >= kParallelScanMinimumBytes
        ? std::min<std::uint32_t>(scan_lanes_, rows_)
        : 1U;
    std::atomic<std::uint32_t> next_tile_row{0};
    const auto scan = [&](std::uint32_t lane) {
        auto& local = lane_delta[lane];
        auto* expanded_row = lane == 0 ? scratch_row_.data()
                                      : lane_scratch_[lane - 1].data();
        for (;;) {
            const auto tile_y = next_tile_row.fetch_add(1, std::memory_order_relaxed);
            if (tile_y >= rows_) break;
            const auto y_begin = tile_y * tile_size_;
            const auto y_end = std::min(height_, y_begin + tile_size_);
            for (std::uint32_t tile_x = 0; tile_x < columns_; ++tile_x)
                tile_has_color_[static_cast<std::size_t>(tile_y) * columns_ +
                                tile_x] = 0;
            for (std::uint32_t y = y_begin; y < y_end; ++y) {
                auto* destination = previous_frame_.data() +
                                    static_cast<std::size_t>(y) * stride_;
                const auto* source = frame.data() +
                                     static_cast<std::size_t>(y) * source_stride;
                if (source_format == PixelFormat::rgb565) {
                    expand_rgb565_row(expanded_row, source, width_,
                                      PixelFormat::xrgb8888);
                    source = expanded_row;
                }
                std::uint64_t row_identity = 1469598103934665603ULL;
                std::uint32_t row_changed_pixels = 0;
            for (std::uint32_t tile_x = 0; tile_x < columns_; ++tile_x) {
                const auto x_begin = tile_x * tile_size_;
                const auto x_end = std::min(width_, x_begin + tile_size_);
                bool tile_has_color = false;
                bool tile_changed = false;
                std::uint32_t tile_left = width_;
                std::uint32_t tile_right = 0;
                for (std::uint32_t x = x_begin; x < x_end; ++x) {
                        const auto offset = static_cast<std::size_t>(x) *
                                            kBytesPerPixel;
                        std::uint32_t source_word = 0;
                        std::uint32_t destination_word = 0;
                        std::memcpy(&source_word, source + offset,
                                    sizeof(source_word));
                        std::memcpy(&destination_word, destination + offset,
                                    sizeof(destination_word));
                        const auto source_rgb = source_word & 0x00ffffffU;
                        const auto destination_rgb =
                            destination_word & 0x00ffffffU;
                        row_identity ^= source_rgb;
                        row_identity *= 1099511628211ULL;
                        tile_has_color = tile_has_color ||
                            (((source_rgb ^ (source_rgb >> 8)) & 0x00ffffU) != 0);

                        const auto pixel = static_cast<std::size_t>(y) * width_ + x;
                        const auto ignored = static_cast<std::uint8_t>(
                            source_word >> 24);
                        if (had_frame && ignored_byte_history_[pixel] != ignored)
                            ++local.ignored_byte_changed_pixels;
                        ignored_byte_history_[pixel] = ignored;
                        if (had_frame && source_rgb == destination_rgb) continue;

                        const std::uint32_t normalized = source_rgb | 0xff000000U;
                        std::memcpy(destination + offset, &normalized,
                                    sizeof(normalized));
                        const auto blue = static_cast<std::uint8_t>(source_rgb);
                        const auto green = static_cast<std::uint8_t>(source_rgb >> 8U);
                        const auto red = static_cast<std::uint8_t>(source_rgb >> 16U);
                        const auto lightest = std::max({red, green, blue});
                        const auto darkest = std::min({red, green, blue});
                        constexpr std::uint8_t kNeutralChromaTolerance = 12;
                        local.changed_target_has_color =
                            local.changed_target_has_color ||
                            lightest - darkest > kNeutralChromaTolerance;
                        full_scene_change_mask_[
                            static_cast<std::size_t>(y) *
                                full_scene_change_mask_stride_ + x / 8U] |=
                            static_cast<std::uint8_t>(1U << (x & 7U));
                        ++local.rgb_changed_pixels;
                        ++row_changed_pixels;
                        tile_left = std::min(tile_left, x);
                        tile_right = std::max(tile_right, x + 1U);
                        tile_changed = true;
                        for (unsigned channel = 0; channel < 3; ++channel) {
                            const auto source_value = static_cast<std::uint8_t>(
                                source_rgb >> (channel * 8U));
                            const auto destination_value = static_cast<std::uint8_t>(
                                destination_rgb >> (channel * 8U));
                            const auto difference = static_cast<std::uint8_t>(
                                source_value > destination_value
                                    ? source_value - destination_value
                                    : destination_value - source_value);
                            local.maximum_rgb_delta =
                                std::max(local.maximum_rgb_delta, difference);
                        }
                        if (!local.has_bounds) {
                            local.left = x;
                            local.top = y;
                            local.right = x + 1U;
                            local.bottom = y + 1U;
                            local.has_bounds = true;
                        } else {
                            local.left = std::min(local.left, x);
                            local.top = std::min(local.top, y);
                            local.right = std::max(local.right, x + 1U);
                            local.bottom = std::max(local.bottom, y + 1U);
                        }
                    }
                if (tile_has_color) {
                    tile_has_color_[static_cast<std::size_t>(tile_y) * columns_ +
                                    tile_x] = 1;
                    changed_content_has_color_ = true;
                }
                if (tile_changed) {
                    const auto tile_index =
                        static_cast<std::size_t>(tile_y) * columns_ + tile_x;
                    changed_tiles_[tile_index] = 1;
                    const Rect row_bounds{
                        static_cast<std::int32_t>(tile_left),
                        static_cast<std::int32_t>(y),
                        static_cast<std::int32_t>(tile_right - tile_left), 1};
                    auto& bounds = full_scene_changed_tile_bounds_[tile_index];
                    bounds = bounds.empty() ? row_bounds : bounds.united(row_bounds);
                }
                }
                full_scene_row_hashes_[y] = row_identity;
                full_scene_row_changed_pixels_[y] = row_changed_pixels;
            }
        }
    };
    if (lanes > 1) {
        std::vector<std::jthread> helpers;
        helpers.reserve(lanes - 1);
        for (std::uint32_t lane = 1; lane < lanes; ++lane)
            helpers.emplace_back(scan, lane);
        scan(0);
        // jthread destruction joins every helper before the results below are
        // reduced or the canonical frame is exposed to the panel owner.
    } else {
        scan(0);
    }

    FullFrameDelta delta;
    delta.first_frame = !had_frame;
    bool has_bounds = false;
    for (std::uint32_t lane = 0; lane < lanes; ++lane) {
        const auto& local = lane_delta[lane];
        delta.rgb_changed_pixels += local.rgb_changed_pixels;
        delta.ignored_byte_changed_pixels += local.ignored_byte_changed_pixels;
        delta.maximum_rgb_delta =
            std::max(delta.maximum_rgb_delta, local.maximum_rgb_delta);
        delta.changed_target_has_color =
            delta.changed_target_has_color || local.changed_target_has_color;
        if (!local.has_bounds) continue;
        if (!has_bounds) {
            delta.bounds = {
                static_cast<std::int32_t>(local.left),
                static_cast<std::int32_t>(local.top),
                static_cast<std::int32_t>(local.right - local.left),
                static_cast<std::int32_t>(local.bottom - local.top)};
            has_bounds = true;
        } else {
            const auto left = std::min<std::int32_t>(delta.bounds.x, local.left);
            const auto top = std::min<std::int32_t>(delta.bounds.y, local.top);
            const auto right = std::max<std::int32_t>(
                delta.bounds.x + delta.bounds.width, local.right);
            const auto bottom = std::max<std::int32_t>(
                delta.bounds.y + delta.bounds.height, local.bottom);
            delta.bounds = {left, top, right - left, bottom - top};
        }
    }
    std::uint64_t scene_identity = 1469598103934665603ULL;
    for (const auto row_identity : full_scene_row_hashes_) {
        scene_identity ^= row_identity;
        scene_identity *= 1099511628211ULL;
    }
    initialized_ = true;
    exact_ = true;
    delta.scene_identity = scene_identity == 0 ? 1 : scene_identity;
    if (!delta.visible_change()) {
        delta.generation = full_scene_generation_;
        last_full_frame_delta_ = delta;
        return {};
    }
    ++full_scene_generation_;
    delta.generation = full_scene_generation_;
    last_full_frame_delta_ = delta;
    return {{0, 0, static_cast<std::int32_t>(width_),
             static_cast<std::int32_t>(height_)}};
}

bool TileDiffer::full_frame_change_intersects(const Rect& region) const noexcept {
    const auto clipped = region.clipped(static_cast<std::int32_t>(width_),
                                        static_cast<std::int32_t>(height_));
    if (clipped.empty()) return false;
    const auto first_x = static_cast<std::uint32_t>(clipped.x) / tile_size_;
    const auto first_y = static_cast<std::uint32_t>(clipped.y) / tile_size_;
    const auto last_x = static_cast<std::uint32_t>(
        clipped.x + clipped.width - 1) / tile_size_;
    const auto last_y = static_cast<std::uint32_t>(
        clipped.y + clipped.height - 1) / tile_size_;
    for (auto y = first_y; y <= last_y; ++y) {
        for (auto x = first_x; x <= last_x; ++x) {
            if (changed_tiles_[static_cast<std::size_t>(y) * columns_ + x] != 0)
                return true;
        }
    }
    return false;
}

std::vector<Rect> TileDiffer::full_frame_changed_damage() const {
    if (!last_full_frame_delta_.visible_change()) return {};

    // Build exact horizontal runs, extending an identical run from the prior
    // row vertically at zero fill. The small-update caller caps changed pixels
    // before asking for this representation; retain a defensive bound for a
    // direct caller presenting pathological checkerboard churn.
    constexpr std::size_t kMaximumRunsBeforeTileFallback = 512;
    std::vector<Rect> runs;
    runs.reserve(static_cast<std::size_t>(
        std::min<std::uint64_t>(last_full_frame_delta_.rgb_changed_pixels, 512)));
    std::vector<std::size_t> previous_row;
    std::vector<std::size_t> current_row;
    for (std::uint32_t y = 0; y < height_; ++y) {
        current_row.clear();
        std::uint32_t x = 0;
        while (x < width_) {
            const auto changed = [&](std::uint32_t candidate) {
                const auto byte = full_scene_change_mask_[
                    static_cast<std::size_t>(y) *
                        full_scene_change_mask_stride_ + candidate / 8U];
                return (byte & static_cast<std::uint8_t>(
                                   1U << (candidate & 7U))) != 0;
            };
            while (x < width_ && !changed(x)) ++x;
            if (x == width_) break;
            const auto left = x;
            while (x < width_ && changed(x)) ++x;
            const auto run_width = x - left;
            auto previous = std::find_if(
                previous_row.begin(), previous_row.end(),
                [&](std::size_t index) {
                    const auto& rect = runs[index];
                    return rect.x == static_cast<std::int32_t>(left) &&
                           rect.width == static_cast<std::int32_t>(run_width) &&
                           rect.y + rect.height == static_cast<std::int32_t>(y);
                });
            if (previous != previous_row.end()) {
                runs[*previous].height += 1;
                current_row.push_back(*previous);
            } else {
                runs.push_back({static_cast<std::int32_t>(left),
                                static_cast<std::int32_t>(y),
                                static_cast<std::int32_t>(run_width), 1});
                current_row.push_back(runs.size() - 1U);
            }
            if (runs.size() > kMaximumRunsBeforeTileFallback) {
                return normalize_damage(full_scene_changed_tile_bounds_,
                                        static_cast<std::int32_t>(width_),
                                        static_cast<std::int32_t>(height_));
            }
        }
        previous_row.swap(current_row);
    }
    return coalesce_precise_damage_for_submission(
        runs, static_cast<std::int32_t>(width_),
        static_cast<std::int32_t>(height_));
}

std::uint64_t TileDiffer::full_frame_rgb_changed_pixels_in_rows(
    std::int32_t row_top, std::int32_t row_bottom) const noexcept {
    const auto top = static_cast<std::uint32_t>(
        std::clamp<std::int32_t>(row_top, 0, static_cast<std::int32_t>(height_)));
    const auto bottom = static_cast<std::uint32_t>(
        std::clamp<std::int32_t>(row_bottom, static_cast<std::int32_t>(top),
                                 static_cast<std::int32_t>(height_)));
    std::uint64_t changed = 0;
    for (auto row = top; row < bottom; ++row)
        changed += full_scene_row_changed_pixels_[row];
    return changed;
}

std::vector<Rect> TileDiffer::changed_exact(std::span<const std::byte> frame,
                                            std::uint32_t source_stride,
                                            PixelFormat source_format) {
    return changed(frame, {}, source_stride, 0, -1, source_format);
}

std::vector<Rect> TileDiffer::changed(std::span<const std::byte> frame,
                                      std::span<const Rect> hinted_damage,
                                      std::uint32_t source_stride,
                                      std::int32_t scan_row_top,
                                      std::int32_t scan_row_bottom,
                                      PixelFormat source_format) {
    const auto source_bpp = bytes_per_pixel(source_format);
    if (source_stride == 0) source_stride = width_ * source_bpp;
    if (source_stride < width_ * source_bpp)
        throw std::invalid_argument("source stride is smaller than the visible row");
    const auto required = static_cast<std::size_t>(source_stride) * height_;
    if (frame.size() < required) throw std::invalid_argument("frame is smaller than its geometry");
    // The first absorbed frame fixes the canonical byte order; later frames in
    // the other order are converted while they are read, so the differ never
    // has to drop its baseline just because a host-composed frame followed a
    // direct one.
    const auto normalized_format = canonical_source_format(source_format);
    if (!initialized_) canonical_format_ = normalized_format;
    const bool convert = initialized_ && canonical_format_ &&
                         normalized_format != *canonical_format_;
    if (convert) ++format_conversions_;
    const auto row_top = static_cast<std::uint32_t>(std::clamp<std::int32_t>(
        scan_row_top, 0, static_cast<std::int32_t>(height_)));
    const auto row_bottom = scan_row_bottom < 0
        ? height_
        : static_cast<std::uint32_t>(std::clamp<std::int32_t>(
              scan_row_bottom, scan_row_top, static_cast<std::int32_t>(height_)));
    const bool row_clamped = row_top != 0 || row_bottom != height_;
    std::fill(candidate_tiles_.begin(), candidate_tiles_.end(),
              static_cast<std::uint8_t>(!initialized_ || hinted_damage.empty()));
    if (initialized_ && !hinted_damage.empty()) {
        for (const auto& candidate : hinted_damage) {
            const auto rect = candidate.clipped(static_cast<std::int32_t>(width_),
                                                static_cast<std::int32_t>(height_));
            if (rect.empty()) continue;
            const auto first_x = static_cast<std::uint32_t>(rect.x) / tile_size_;
            const auto first_y = static_cast<std::uint32_t>(rect.y) / tile_size_;
            const auto last_x = static_cast<std::uint32_t>(rect.x + rect.width - 1) / tile_size_;
            const auto last_y = static_cast<std::uint32_t>(rect.y + rect.height - 1) / tile_size_;
            for (auto y = first_y; y <= last_y; ++y)
                for (auto x = first_x; x <= last_x; ++x)
                    candidate_tiles_[static_cast<std::size_t>(y) * columns_ + x] = 1;
        }
    }
    const bool scanned_complete_frame =
        std::all_of(candidate_tiles_.begin(), candidate_tiles_.end(),
                    [](std::uint8_t candidate) { return candidate != 0; });

    changed_content_has_color_ = false;
    std::fill(changed_tiles_.begin(), changed_tiles_.end(), 0);
    // Row-major comparison. The obvious tile-by-tile walk re-reads memory in
    // 128-byte slivers with a 6.3 KiB stride between them, which defeated the
    // prefetcher badly enough to cost ~76 ms per frame on the device. Walking
    // each pixel row once, comparing the whole candidate run with a single
    // memcmp and only chunk-scanning rows that differ, turns the common
    // mostly-unchanged frame into two sequential streams.
    const auto scan_tile_row = [&](std::uint32_t tile_row,
                                   std::byte* scratch_data) {
        const auto row_base = static_cast<std::size_t>(tile_row) * columns_;
        std::uint32_t first_candidate = columns_;
        std::uint32_t last_candidate = 0;
        for (std::uint32_t x = 0; x < columns_; ++x) {
            if (!candidate_tiles_[row_base + x]) continue;
            first_candidate = std::min(first_candidate, x);
            last_candidate = x;
            if (!initialized_) {
                changed_tiles_[row_base + x] = 1;
            }
        }
        if (first_candidate == columns_) return;
        if (initialized_) {
            const auto top = std::max(tile_row * tile_size_, row_top);
            const auto bottom = std::min({height_, (tile_row + 1) * tile_size_,
                                          row_bottom});
            if (bottom <= top) return;
            const auto span_left = first_candidate * tile_size_;
            const auto span_right = std::min(width_, (last_candidate + 1) * tile_size_);
            const auto span_bytes =
                static_cast<std::size_t>(span_right - span_left) * kBytesPerPixel;
            for (std::uint32_t y = top; y < bottom; ++y) {
                const auto source_offset = static_cast<std::size_t>(y) * source_stride +
                                           static_cast<std::size_t>(span_left) *
                                               source_bpp;
                const auto cached_offset = static_cast<std::size_t>(y) * stride_ +
                                           static_cast<std::size_t>(span_left) *
                                               kBytesPerPixel;
                const std::byte* source_row = frame.data() + source_offset;
                const std::byte* cached_row = previous_frame_.data() + cached_offset;
                std::size_t mismatch = span_bytes;
                // `staged` means the bytes from `mismatch` onwards live in the
                // lane's cache-resident scratch row rather than the source.
                bool staged = false;
                if (source_format == PixelFormat::rgb565) {
                    // Expand this candidate span directly into the lane's one
                    // cache-resident row. No full-frame expansion survives the
                    // call, and each packed source pixel is still read once.
                    expand_rgb565_row(scratch_data, source_row,
                                      span_right - span_left,
                                      canonical_format_.value_or(
                                          PixelFormat::xrgb8888));
                    staged = true;
                    mismatch = first_rgb_mismatch(scratch_data, cached_row,
                                                  span_bytes);
                    if (mismatch == span_bytes) continue;
                } else if (convert) {
                    // Read the span once, converting it into the scratch row;
                    // the compare and the fold below then run cache to cache
                    // in the canonical byte order.
                    convert_row(scratch_data, source_row, span_bytes);
                    staged = true;
                    mismatch = first_rgb_mismatch(scratch_data, cached_row, span_bytes);
                    if (mismatch == span_bytes) continue;
                } else if (single_read_) {
                    // The guest buffer is write-combined: reads are uncached
                    // and cost full memory latency, so each byte may be
                    // touched only once. Compare forward in blocks; at the
                    // first differing block, stream the untouched remainder
                    // into the cached scratch row in one sequential pass.
                    // Everything after that - per-tile classification and the
                    // fold into the canonical frame - runs cache to cache.
                    // Rows that compare equal cost exactly the old single
                    // pass and dirty no cache lines.
                    constexpr std::size_t kBlock = 64;
                    std::size_t offset = 0;
                    while (offset < span_bytes) {
                        const auto step = std::min(kBlock, span_bytes - offset);
                        if (rgb_span_differs(source_row + offset, cached_row + offset,
                                             step)) {
                            mismatch = offset;
                            break;
                        }
                        offset += step;
                    }
                    if (mismatch == span_bytes) continue;
                    std::memcpy(scratch_data + mismatch, source_row + mismatch,
                                span_bytes - mismatch);
                    staged = true;
                } else {
                    if (!rgb_span_differs(source_row, cached_row, span_bytes)) continue;
                    mismatch = 0;
                }
                for (std::uint32_t x = first_candidate; x <= last_candidate; ++x) {
                    const auto index = row_base + x;
                    if (!candidate_tiles_[index]) continue;
                    const auto left = x * tile_size_;
                    const auto right = std::min(width_, left + tile_size_);
                    const auto chunk_bytes =
                        static_cast<std::size_t>(right - left) * kBytesPerPixel;
                    const auto span_chunk =
                        static_cast<std::size_t>(left - span_left) * kBytesPerPixel;
                    const auto cached_chunk = static_cast<std::size_t>(y) * stride_ +
                                              static_cast<std::size_t>(left) *
                                                  kBytesPerPixel;
                    // Bytes before the first mismatching block are equal by
                    // construction; a chunk fully inside that prefix cannot
                    // have changed on this row and was never copied.
                    if (staged && span_chunk + chunk_bytes <= mismatch) continue;
                    const std::byte* chunk_source =
                        staged ? scratch_data + span_chunk
                               : frame.data() + static_cast<std::size_t>(y) *
                                         source_stride +
                                     static_cast<std::size_t>(left) * source_bpp;
                    // The scratch row is valid only from the mismatch offset;
                    // clip the leading bytes of a chunk that straddles it.
                    auto compare_from = chunk_source;
                    auto cached_from = previous_frame_.data() + cached_chunk;
                    auto compare_bytes = chunk_bytes;
                    if (staged && span_chunk < mismatch) {
                        const auto skip = mismatch - span_chunk;
                        compare_from += skip;
                        cached_from += skip;
                        compare_bytes -= skip;
                    }
                    if (!changed_tiles_[index] &&
                        rgb_span_differs(compare_from, cached_from, compare_bytes)) {
                        changed_tiles_[index] = 1;
                    }
                    if (changed_tiles_[index])
                        std::memcpy(previous_frame_.data() + cached_chunk +
                                        (compare_from - chunk_source),
                                    compare_from, compare_bytes);
                }
            }
        }
        for (std::uint32_t x = first_candidate; x <= last_candidate; ++x) {
            if (!changed_tiles_[row_base + x]) continue;
            if (initialized_) classify_tile(x, tile_row);
            else remember_tile(frame, source_stride, source_format, x, tile_row, row_top,
                               row_bottom);
        }
    };
    // A single in-order core cannot keep enough write-combined reads in
    // flight, so big scans spread over lanes. Tile rows partition every
    // tile's flags and canonical rows exclusively and each lane owns its
    // scratch row, so the walk itself is unchanged. The uninitialized first
    // frame stays serial: remember_tile absorbs everything once.
    constexpr std::uint64_t kParallelScanMinimumBytes = 1U << 20;
    const auto candidate_count = static_cast<std::uint64_t>(
        std::count(candidate_tiles_.begin(), candidate_tiles_.end(),
                   std::uint8_t{1}));
    const auto scan_bytes =
        candidate_count * tile_size_ * tile_size_ * kBytesPerPixel;
    const auto lanes = (initialized_ && scan_lanes_ > 1 &&
                        scan_bytes >= kParallelScanMinimumBytes)
        ? std::min<std::uint32_t>(scan_lanes_, rows_)
        : 1U;
    if (lanes > 1) {
        std::atomic<std::uint32_t> next_tile_row{0};
        const auto worker = [&](std::byte* scratch_data) {
            for (;;) {
                const auto tile_row =
                    next_tile_row.fetch_add(1, std::memory_order_relaxed);
                if (tile_row >= rows_) break;
                scan_tile_row(tile_row, scratch_data);
            }
        };
        std::vector<std::jthread> helpers;
        helpers.reserve(lanes - 1);
        for (std::uint32_t lane = 1; lane < lanes; ++lane)
            helpers.emplace_back(worker, lane_scratch_[lane - 1].data());
        worker(scratch_row_.data());
        // jthread destruction joins every helper before the canonical state
        // is consumed below.
    } else {
        for (std::uint32_t tile_row = 0; tile_row < rows_; ++tile_row)
            scan_tile_row(tile_row, scratch_row_.data());
    }
    initialized_ = true;
    // A clamped scan deliberately left rows unread; it can verify nothing
    // about them and must not claim panel-wide exactness.
    exact_ = scanned_complete_frame && !row_clamped;
    row_runs_.clear();
    for (std::uint32_t y = 0; y < rows_; ++y) {
        std::uint32_t x = 0;
        while (x < columns_) {
            while (x < columns_ &&
                   !changed_tiles_[static_cast<std::size_t>(y) * columns_ + x]) ++x;
            if (x == columns_) break;
            const auto start = x;
            while (x < columns_ &&
                   changed_tiles_[static_cast<std::size_t>(y) * columns_ + x]) ++x;
            const auto left = start * tile_size_;
            const auto top = y * tile_size_;
            row_runs_.push_back({
                static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
                static_cast<std::int32_t>(std::min(width_, x * tile_size_) - left),
                static_cast<std::int32_t>(std::min(height_, top + tile_size_) - top)});
        }
    }
    std::vector<Rect> merged;
    merged.reserve(row_runs_.size());
    for (const auto& rect : row_runs_) {
        auto match = std::find_if(merged.begin(), merged.end(), [&](const Rect& existing) {
            return existing.x == rect.x && existing.width == rect.width &&
                   existing.y + existing.height == rect.y;
        });
        if (match == merged.end()) merged.push_back(rect);
        else match->height += rect.height;
    }
    return normalize_damage(merged, static_cast<std::int32_t>(width_),
                            static_cast<std::int32_t>(height_));
}

void TileDiffer::reset() {
    initialized_ = false;
    exact_ = false;
    canonical_format_.reset();
    changed_content_has_color_ = false;
    std::fill(tile_has_color_.begin(), tile_has_color_.end(), 0);
    std::fill(ignored_byte_history_.begin(), ignored_byte_history_.end(), 0);
    std::fill(full_scene_row_changed_pixels_.begin(),
              full_scene_row_changed_pixels_.end(), 0);
    std::fill(full_scene_changed_tile_bounds_.begin(),
              full_scene_changed_tile_bounds_.end(), Rect{});
    std::fill(full_scene_change_mask_.begin(),
              full_scene_change_mask_.end(), 0);
    last_full_frame_delta_ = {};
}
} // namespace rm::android
