// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rm::android {

// Result of Color #6's complete-scene comparison. The panel-visible channels
// are the first three bytes for both supported 32-bit formats; byte three is
// alpha for RGBA and unused X for XRGB, so it is measured for diagnostics but
// never allowed to manufacture a panel update.
struct FullFrameDelta {
    bool first_frame{};
    std::uint64_t rgb_changed_pixels{};
    std::uint64_t ignored_byte_changed_pixels{};
    std::uint8_t maximum_rgb_delta{};
    // True when any changed destination pixel carries meaningful chroma.
    // RGB565 expands nominal grey with a few channel levels of quantisation
    // skew, so this uses the panel-conditioning tolerance rather than exact
    // channel equality.
    bool changed_target_has_color{};
    Rect bounds{};
    std::uint64_t generation{};
    // FNV-1a over the complete normalized RGB scene. This lets displayd
    // recognize A -> transient B -> A even though the candidate-to-candidate
    // comparison quite correctly reports the final transition as changed.
    std::uint64_t scene_identity{};

    [[nodiscard]] bool visible_change() const noexcept {
        return first_frame || rgb_changed_pixels != 0;
    }
};

class TileDiffer {
public:
    TileDiffer(std::uint32_t width = kDisplayWidth, std::uint32_t height = kDisplayHeight,
               std::uint32_t stride = kDisplayStride, std::uint32_t tile_size = 32);

    // scan_row_top/scan_row_bottom clamp which PIXEL ROWS the scan may read
    // from the source and fold into the canonical copy. The differ works on
    // 32-pixel tiles and the system-bar edges sit mid-tile, so without the
    // clamp a hint ending at the bar edge still made the boundary tile's
    // compare read the bar rows - which, on a retained-bars present, are the
    // application's own pixels, not bars. Rows outside the clamp are neither
    // compared, copied, nor reported. A clamped scan never claims exactness.
    //
    // source_format names the byte order of `frame`. The canonical copy keeps
    // the order of the first frame absorbed after construction or reset();
    // a frame in the other 32-bit order is converted on ingestion, so an
    // identical image is zero damage whichever producer path delivered it.
    // Only the three panel-visible channels are compared: byte three is alpha
    // for RGBA and unused X for XRGB and cannot manufacture a panel update.
    [[nodiscard]] std::vector<Rect> changed(std::span<const std::byte> frame,
                                            std::span<const Rect> hinted_damage,
                                            std::uint32_t source_stride = 0,
                                            std::int32_t scan_row_top = 0,
                                            std::int32_t scan_row_bottom = -1,
                                            PixelFormat source_format = PixelFormat::xrgb8888);
    // Verify the complete visible source against the canonical copy. This is
    // intentionally separate from changed(..., {}) so callers cannot
    // accidentally turn a full-quality/panel-wide presentation into a replay
    // of a cache which was updated only through producer hints.
    [[nodiscard]] std::vector<Rect> changed_exact(
        std::span<const std::byte> frame, std::uint32_t source_stride = 0,
        PixelFormat source_format = PixelFormat::xrgb8888);
    // Latest-frame motion path. Producer damage is already conservative and
    // complete, so comparing it against the previous position only adds an
    // uncached read-dependent branch. Copy every declared pixel at full
    // resolution into the canonical host frame and return the declared area;
    // colour classification is deliberately deferred to the terminal repair.
    [[nodiscard]] std::vector<Rect> accept_damage(
        std::span<const std::byte> frame, std::span<const Rect> hinted_damage,
        std::uint32_t source_stride = 0,
        PixelFormat source_format = PixelFormat::xrgb8888);
    // Color #6 reference path. Replace the complete canonical image and report
    // either no work for identical panel-visible RGB or the whole panel for
    // any RGB difference. It never consults producer damage. While doing that
    // exact scan it also remembers which tiles genuinely changed; callers may
    // use full_frame_changed_damage() for the bounded small-update exception,
    // without falling back to the producer's incomplete damage metadata. The
    // ignored alpha/X byte is normalized in the canonical panel copy, while
    // its changes remain available as diagnostics.
    //
    // A source in the other byte order than the canonical copy re-initialises
    // the differ exactly as the former displayd-side reset did: the frame is
    // then a first frame and the whole panel is reported.
    [[nodiscard]] std::vector<Rect> accept_full_frame(
        std::span<const std::byte> frame, std::uint32_t source_stride = 0,
        PixelFormat source_format = PixelFormat::xrgb8888);
    // Byte order of last_frame(). Unset until a frame has been absorbed after
    // construction or reset(); every consumer of the canonical copy must read
    // it in this order, never in the wire order of the frame that happened to
    // arrive last.
    [[nodiscard]] std::optional<PixelFormat> canonical_format() const noexcept {
        return canonical_format_;
    }
    // Frames converted from the other byte order since construction.
    [[nodiscard]] std::uint64_t format_conversions() const noexcept {
        return format_conversions_;
    }
    [[nodiscard]] const FullFrameDelta& full_frame_delta() const noexcept {
        return last_full_frame_delta_;
    }
    // Pixel-derived regions proven different by the most recent complete RGB
    // scan. Empty after an identical/alpha-only frame. The full scan records a
    // one-bit exact mask, then this accessor turns its horizontal runs into a
    // bounded number of low-fill rectangles. A changing digit therefore does
    // not re-drive the unchanged coloured pixels in its tile/bounding box.
    // This is intentionally unavailable from producer hints: Color clean uses
    // it only for a genuinely small clock, battery, caret or similar change
    // while retaining complete-scene comparison for everything else.
    [[nodiscard]] std::vector<Rect> full_frame_changed_damage() const;
    // True when Color #6's most recent complete RGB scan found at least one
    // genuinely changed panel-visible pixel inside `region`. This observes
    // the scan that already happened; it never consults producer damage.
    [[nodiscard]] bool full_frame_change_intersects(const Rect& region) const noexcept;
    // Exact RGB count in a full-width row band from the most recent Color #6
    // scan. Unlike tile-rounded damage, this lets endpoint ownership exclude
    // a clock/status redraw which straddles the application-band boundary.
    [[nodiscard]] std::uint64_t full_frame_rgb_changed_pixels_in_rows(
        std::int32_t row_top, std::int32_t row_bottom) const noexcept;
    [[nodiscard]] std::uint64_t full_scene_generation() const noexcept {
        return full_scene_generation_;
    }
    // The guest frame usually lives in write-combined memory, where every read
    // costs full memory latency. The single-read walk promises each source
    // byte is loaded at most once per presentation; disabling it restores the
    // straight memcmp walk for A/B comparison.
    void set_single_read(bool enabled) noexcept { single_read_ = enabled; }
    // Splits the normal scan across CPU lanes for large candidate areas. One
    // in-order core exposes too little memory-level parallelism against a
    // write-combined direct frame, and a full-band scan measured 50-100 ms
    // single-lane. Tile rows partition the walk with no shared tile state;
    // each lane gets its own scratch row. Small scans stay serial, and one
    // lane restores the previous behaviour exactly.
    void set_scan_lanes(std::uint32_t lanes) noexcept;
    [[nodiscard]] bool changed_content_has_color() const noexcept {
        return changed_content_has_color_.load(std::memory_order_relaxed);
    }
    // Canonical tightly packed copy of the visible pixels from the last frame.
    // The guest may supply padded GPU rows, while every panel consumer uses
    // this stable native layout. The panel path may flatten mono updates to
    // luminance, so the settle requalify also re-presents from this copy.
    [[nodiscard]] std::span<const std::byte> last_frame() const noexcept {
        return previous_frame_;
    }
    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    // True only when every visible tile was consumed from the most recent
    // source buffer. A bounded producer hint makes the canonical image
    // conservative-but-unverified until an exact scan (or a full-coverage
    // update) repairs it.
    [[nodiscard]] bool is_exact() const noexcept { return exact_; }
    // Whether the current content inside these rects contains colour, tracked
    // per tile as frames are remembered. Unlike changed_content_has_color(),
    // which describes only this frame's delta, this answers for a region whose
    // pixels may not have changed in a long time - exactly what the settle
    // requalify needs when choosing between a colour and a mono waveform.
    [[nodiscard]] bool content_has_color(std::span<const Rect> rects) const noexcept;
    void reclassify(std::span<const Rect> rects) noexcept;
    void reset();

private:
    void classify_tile(std::uint32_t tile_x, std::uint32_t tile_y);
    void remember_tile(std::span<const std::byte> frame,
                       std::uint32_t source_stride,
                       PixelFormat source_format,
                       std::uint32_t tile_x, std::uint32_t tile_y,
                       std::uint32_t row_top, std::uint32_t row_bottom);

    std::uint32_t width_;
    std::uint32_t height_;
    std::uint32_t stride_;
    std::uint32_t tile_size_;
    std::uint32_t columns_;
    std::uint32_t rows_;
    std::vector<std::byte> previous_frame_;
    // Reused on every frame; at native geometry these replace two allocations
    // and bit-proxy walks across 3,510 tile flags per presentation.
    std::vector<std::uint8_t> candidate_tiles_;
    std::vector<std::uint8_t> changed_tiles_;
    std::vector<std::uint8_t> tile_has_color_;
    // Raw byte-three history is separate from previous_frame_: the latter is
    // the opaque panel-facing canonical and always carries 0xff in that byte.
    // Keeping the producer history lets diagnostics count genuine alpha/X
    // churn without ever feeding it back into scene identity.
    std::vector<std::uint8_t> ignored_byte_history_;
    // Per-row hashes let Color #6 compare/copy tile-row bands on several CPU
    // lanes, then fold their results in deterministic display order without a
    // second read of the guest buffer.
    std::vector<std::uint64_t> full_scene_row_hashes_;
    std::vector<std::uint32_t> full_scene_row_changed_pixels_;
    std::vector<Rect> full_scene_changed_tile_bounds_;
    std::uint32_t full_scene_change_mask_stride_{};
    std::vector<std::uint8_t> full_scene_change_mask_;
    std::vector<Rect> row_runs_;
    // One visible row, cache-resident: the destination of the single uncached
    // read a changed row pays; every compare and fold then runs cached.
    std::vector<std::byte> scratch_row_;
    std::uint32_t scan_lanes_{1};
    // One extra scratch row per helper lane; the caller lane keeps using
    // scratch_row_.
    std::vector<std::vector<std::byte>> lane_scratch_;
    // Written concurrently by scan lanes via classify_tile; only ever set
    // true during a scan, so relaxed ordering suffices.
    std::atomic<bool> changed_content_has_color_{false};
    std::optional<PixelFormat> canonical_format_;
    std::uint64_t format_conversions_{};
    FullFrameDelta last_full_frame_delta_{};
    std::uint64_t full_scene_generation_{};
    bool initialized_{false};
    bool exact_{false};
    bool single_read_{true};
};

} // namespace rm::android
