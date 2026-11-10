// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/ink_state.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace rm::android {

PenRefreshGesture::PenRefreshGesture(std::uint64_t long_press_ns,
                                     std::int32_t movement_slop_px) noexcept
    : long_press_ns_(long_press_ns),
      movement_slop_sq_(static_cast<std::int64_t>(std::max(0, movement_slop_px)) *
                        std::max(0, movement_slop_px)) {}

PenRefreshGestureAction PenRefreshGesture::update(
    bool touching, Point point, std::uint64_t event_time_ns) noexcept {
    if (suppress_until_lift_) {
        if (!touching) suppress_until_lift_ = false;
        return PenRefreshGestureAction::none;
    }
    if (touching) {
        if (!active_) {
            active_ = true;
            down_time_ns_ = event_time_ns;
            origin_ = point;
            maximum_distance_sq_ = 0;
        } else {
            const auto dx = static_cast<std::int64_t>(point.x) - origin_.x;
            const auto dy = static_cast<std::int64_t>(point.y) - origin_.y;
            maximum_distance_sq_ = std::max(maximum_distance_sq_, dx * dx + dy * dy);
        }
        return PenRefreshGestureAction::none;
    }
    if (!active_) return PenRefreshGestureAction::none;

    const auto duration_ns = event_time_ns >= down_time_ns_
        ? event_time_ns - down_time_ns_ : 0;
    const bool long_stationary_tap = duration_ns >= long_press_ns_ &&
                                     maximum_distance_sq_ <= movement_slop_sq_;
    active_ = false;
    down_time_ns_ = 0;
    maximum_distance_sq_ = 0;
    return long_stationary_tap ? PenRefreshGestureAction::open_quick_mode
                               : PenRefreshGestureAction::refresh;
}

void PenRefreshGesture::reset(bool suppress_until_lift) noexcept {
    active_ = false;
    down_time_ns_ = 0;
    maximum_distance_sq_ = 0;
    suppress_until_lift_ = suppress_until_lift;
}

void InkState::enable(Rect surface, std::uint32_t rgba, std::uint16_t base_width) {
    surface_ = surface.clipped(kDisplayWidth, kDisplayHeight);
    enabled_ = !surface_.empty(); rgba_ = rgba;
    base_width_ = std::max<std::uint16_t>(1, base_width);
    touching_ = false; last_point_.reset(); dirty_regions_.clear();
}

void InkState::disable() { enabled_ = false; touching_ = false; last_point_.reset(); }

std::optional<InkSegment> InkState::sample(Point point, std::uint16_t pressure, bool touching,
                                           std::uint64_t event_time_ns) {
    if (!enabled_ || !touching) {
        if (touching_ && !touching) end_stroke(event_time_ns);
        touching_ = false; last_point_.reset(); return std::nullopt;
    }
    const auto surface_right = static_cast<std::int64_t>(surface_.x) + surface_.width;
    const auto surface_bottom = static_cast<std::int64_t>(surface_.y) + surface_.height;
    if (point.x < surface_.x || point.y < surface_.y || point.x >= surface_right ||
        point.y >= surface_bottom) return std::nullopt;
    touching_ = true;
    const auto pressure_width = static_cast<std::uint16_t>(
        std::clamp<std::uint32_t>(base_width_ + pressure / 1024U, 1U, 32U));
    // Emit a zero-length segment on first contact. Quill renders that as a
    // dot, eliminating the visible wait for the second evdev sample while the
    // app still receives the untouched original input stream.
    InkSegment segment{last_point_.value_or(point), point, pressure,
                       pressure_width, event_time_ns};
    const auto margin = static_cast<std::int32_t>(pressure_width) + 2;
    const auto left = std::min(segment.from.x, segment.to.x) - margin;
    const auto top = std::min(segment.from.y, segment.to.y) - margin;
    const auto right = std::max(segment.from.x, segment.to.x) + margin;
    const auto bottom = std::max(segment.from.y, segment.to.y) + margin;
    dirty_regions_.push_back(Rect{left, top, right - left + 1, bottom - top + 1}.clipped(
        kDisplayWidth, kDisplayHeight));
    last_point_ = point; overlay_pending_ = true; return segment;
}

void InkState::end_stroke(std::uint64_t final_event_time_ns) {
    touching_ = false; last_point_.reset(); stroke_end_ns_ = final_event_time_ns;
}

void InkState::frame_committed(std::uint64_t frame_time_ns, std::uint32_t hints) {
    if (!overlay_pending_ || stroke_end_ns_ == 0 || frame_time_ns < stroke_end_ns_ ||
        (hints & hint_stroke_committed) == 0) return;
    overlay_pending_ = false; stroke_end_ns_ = 0; dirty_regions_.clear();
}

std::uint64_t InkLease::deadline(std::uint64_t lease_ms,
                                 std::uint64_t now_ns) noexcept {
    if (lease_ms == 0) return 0;
    constexpr auto million = std::uint64_t{1'000'000};
    if (lease_ms > (std::numeric_limits<std::uint64_t>::max() - now_ns) / million)
        return std::numeric_limits<std::uint64_t>::max();
    return now_ns + lease_ms * million;
}

void InkLease::activate(std::string owner, std::uint64_t lease_ms,
                        std::uint64_t now_ns) noexcept {
    owner_ = std::move(owner);
    deadline_ns_ = deadline(lease_ms, now_ns);
}

bool InkLease::renew(std::string_view owner, std::uint64_t lease_ms,
                     std::uint64_t now_ns) noexcept {
    if (!owned_by(owner) || lease_ms == 0 || expired(now_ns)) return false;
    deadline_ns_ = deadline(lease_ms, now_ns);
    return true;
}

bool InkLease::owned_by(std::string_view owner) const noexcept {
    return !owner_.empty() && owner_ == owner;
}

bool InkLease::expired(std::uint64_t now_ns) const noexcept {
    return !owner_.empty() && deadline_ns_ != 0 && now_ns >= deadline_ns_;
}

std::optional<std::uint64_t> InkLease::deadline_ns() const noexcept {
    if (owner_.empty() || deadline_ns_ == 0) return std::nullopt;
    return deadline_ns_;
}

void InkLease::clear() noexcept {
    owner_.clear();
    deadline_ns_ = 0;
}

InkOverlay::InkOverlay(std::uint64_t commit_grace_ns, std::size_t maximum_segments,
                       std::uint64_t explicit_commit_wait_ns,
                       std::uint64_t commit_clock_slack_ns)
    : commit_grace_ns_(commit_grace_ns),
      maximum_segments_(std::max<std::size_t>(1, maximum_segments)),
      explicit_commit_wait_ns_(explicit_commit_wait_ns),
      commit_clock_slack_ns_(commit_clock_slack_ns) {}

void InkOverlay::accept(const InkEventWire& event) {
    switch (event.kind) {
    case InkEventKind::session_start:
        clear();
        explicit_frame_commits_ =
            (event.reserved & ink_flag_explicit_frame_commits) != 0;
        automatic_frame_commits_ =
            (event.reserved & ink_flag_automatic_frame_commits) != 0;
        // The modes are deliberately exclusive. Treat a malformed session as
        // legacy rather than risking two disagreeing reconciliation rules.
        if (explicit_frame_commits_ && automatic_frame_commits_) {
            explicit_frame_commits_ = false;
            automatic_frame_commits_ = false;
        }
        break;
    case InkEventKind::stroke_begin:
        if (strokes_.empty() || strokes_.back().end_time_ns != 0) strokes_.emplace_back();
        strokes_.back().begin_time_ns = event.event_time_ns;
        break;
    case InkEventKind::segment:
        if (strokes_.empty() || strokes_.back().end_time_ns != 0) strokes_.emplace_back();
        if (strokes_.back().begin_time_ns == 0)
            strokes_.back().begin_time_ns = event.event_time_ns;
        strokes_.back().segments.push_back(event);
        ++segment_count_;
        enforce_limit();
        break;
    case InkEventKind::stroke_end:
        if (strokes_.empty()) strokes_.emplace_back();
        if (strokes_.back().end_time_ns == 0) {
            strokes_.back().end_time_ns = event.event_time_ns;
            strokes_.back().end_observed_time_ns = event.observed_time_ns;
        }
        break;
    case InkEventKind::frame_commit:
        if (event.event_time_ns > committed_sample_time_ns_) {
            committed_sample_time_ns_ = event.event_time_ns;
            committed_frame_ready_ns_ = event.observed_time_ns;
        } else if (event.event_time_ns == committed_sample_time_ns_ &&
                   event.observed_time_ns != 0 &&
                   event.observed_time_ns > committed_frame_ready_ns_) {
            committed_frame_ready_ns_ = event.observed_time_ns;
        }
        break;
    case InkEventKind::clear:
        clear();
        break;
    case InkEventKind::panel_refresh:
        // This is a display-control edge, not retained ink state. displayd
        // consumes it before calling into the overlay, but keeping accept()
        // explicitly inert makes the protocol safe for other consumers too.
        break;
    }
}

bool InkOverlay::explicit_commit_covers(const Stroke& stroke) const noexcept {
    if (!explicit_frame_commits_ || stroke.end_time_ns == 0 ||
        committed_frame_ready_ns_ == 0) return false;
    const bool sample_covers = committed_sample_time_ns_ >= stroke.end_time_ns ||
        stroke.end_time_ns - committed_sample_time_ns_ <= commit_clock_slack_ns_;
    // A same-timestamp sample from an earlier draw must not retire the stroke.
    // Require the published draw itself to finish no earlier than the host's
    // pen-up observation (with the same small cross-path scheduling slack).
    const bool draw_follows_end = stroke.end_observed_time_ns == 0 ||
        committed_frame_ready_ns_ >= stroke.end_observed_time_ns ||
        stroke.end_observed_time_ns - committed_frame_ready_ns_ <= commit_clock_slack_ns_;
    return sample_covers && draw_follows_end;
}

bool InkOverlay::automatic_commit_covers(const Stroke& stroke) const noexcept {
    if (!automatic_frame_commits_ || stroke.end_time_ns == 0 ||
        automatic_frame_time_ns_ == 0 || automatic_frame_ready_ns_ == 0)
        return false;
    return automatic_frame_time_ns_ >= stroke.end_time_ns ||
           stroke.end_time_ns - automatic_frame_time_ns_ <= commit_clock_slack_ns_;
}

bool InkOverlay::frame_explicitly_commits(std::uint64_t frame_time_ns,
                                          std::uint32_t hints) const noexcept {
    if ((hints & hint_stroke_committed) == 0 || strokes_.empty() ||
        frame_time_ns < committed_frame_ready_ns_) return false;
    for (const auto& stroke : strokes_) {
        if (!explicit_commit_covers(stroke)) return false;
    }
    return true;
}

bool InkOverlay::stroke_active() const noexcept {
    return !strokes_.empty() && strokes_.back().end_time_ns == 0;
}

std::optional<std::uint64_t> InkOverlay::committed_frame_floor() const noexcept {
    if (stroke_active() || strokes_.empty()) return std::nullopt;
    if (explicit_frame_commits_) {
        for (const auto& stroke : strokes_)
            if (!explicit_commit_covers(stroke)) return std::nullopt;
        return committed_frame_ready_ns_;
    }
    if (automatic_frame_commits_) {
        for (const auto& stroke : strokes_)
            if (!automatic_commit_covers(stroke)) return std::nullopt;
        return automatic_frame_time_ns_;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> InkOverlay::fallback_wait_ns(
    std::uint64_t now_ns) const noexcept {
    if (!frame_gate_enabled() || strokes_.empty() || stroke_active()) return std::nullopt;
    const auto observed = strokes_.back().end_observed_time_ns;
    if (observed == 0 || now_ns >= observed + explicit_commit_wait_ns_) return 0;
    return observed + explicit_commit_wait_ns_ - now_ns;
}

InkOverlay::FrameGate InkOverlay::gate_frame(std::uint64_t frame_time_ns,
                                              std::uint32_t hints,
                                              std::uint64_t now_ns) const noexcept {
    if (!frame_gate_enabled() || strokes_.empty()) return {};
    if (stroke_active()) return {FrameAction::hold, 0};
    if ((explicit_frame_commits_ && frame_explicitly_commits(frame_time_ns, hints)) ||
        (automatic_frame_commits_ && committed_frame_floor() &&
         frame_time_ns >= *committed_frame_floor()))
        return {};
    const auto wait = fallback_wait_ns(now_ns);
    if (!wait || *wait == 0) return {};
    return {FrameAction::wait_for_commit, *wait};
}

std::vector<Rect> InkOverlay::probe_regions(std::uint32_t width,
                                            std::uint32_t height) const {
    std::vector<Rect> result;
    // A dropped input packet can create one long segment. Probe along the line
    // instead of turning its bounding box into an expensive and weak match.
    for (const auto& stroke : strokes_) {
        for (const auto& segment : stroke.segments) {
            const auto radius = std::max<std::int32_t>(3, segment.width_px / 2 + 3);
            const auto dx = std::abs(segment.to_x - segment.from_x);
            const auto dy = std::abs(segment.to_y - segment.from_y);
            const auto distance = std::max(dx, dy);
            const auto spacing = std::max<std::int32_t>(4, radius);
            const auto steps = std::max<std::int32_t>(1, (distance + spacing - 1) / spacing);
            for (std::int32_t step = 0; step <= steps; ++step) {
                const auto x = segment.from_x +
                    static_cast<std::int64_t>(segment.to_x - segment.from_x) * step / steps;
                const auto y = segment.from_y +
                    static_cast<std::int64_t>(segment.to_y - segment.from_y) * step / steps;
                auto rect = Rect{static_cast<std::int32_t>(x) - radius,
                                 static_cast<std::int32_t>(y) - radius,
                                 radius * 2 + 1, radius * 2 + 1}
                                .clipped(static_cast<std::int32_t>(width),
                                         static_cast<std::int32_t>(height));
                if (!rect.empty()) result.push_back(rect);
            }
        }
    }
    return result;
}

bool InkOverlay::observe_automatic_frame(
    std::span<const std::byte> candidate, std::uint32_t candidate_stride,
    std::span<const std::byte> baseline, std::uint32_t baseline_stride,
    std::uint64_t frame_time_ns, std::uint64_t now_ns,
    std::uint32_t width, std::uint32_t height,
    PixelFormat candidate_format, PixelFormat baseline_format) noexcept {
    const auto candidate_bpp = bytes_per_pixel(candidate_format);
    const auto baseline_bpp = bytes_per_pixel(baseline_format);
    if (!automatic_frame_commits_ || strokes_.empty() || stroke_active() ||
        width == 0 || height == 0 ||
        !supported_pixel_format(candidate_format) ||
        !supported_pixel_format(baseline_format) ||
        candidate_stride < width * candidate_bpp ||
        baseline_stride < width * baseline_bpp ||
        candidate.size() < static_cast<std::size_t>(candidate_stride) * height ||
        baseline.size() < static_cast<std::size_t>(baseline_stride) * height)
        return false;
    for (const auto& stroke : strokes_) {
        if (stroke.end_time_ns == 0 ||
            (frame_time_ns < stroke.end_time_ns &&
             stroke.end_time_ns - frame_time_ns > commit_clock_slack_ns_))
            return false;
    }
    const auto regions = probe_regions(width, height);
    if (regions.empty()) return false;
    std::size_t changed_regions = 0;
    std::size_t changed_pixels = 0;
    for (const auto& rect : regions) {
        std::size_t region_changes = 0;
        for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
            auto candidate_offset = static_cast<std::size_t>(y) * candidate_stride +
                                    static_cast<std::size_t>(rect.x) * candidate_bpp;
            auto baseline_offset = static_cast<std::size_t>(y) * baseline_stride +
                                   static_cast<std::size_t>(rect.x) * baseline_bpp;
            for (std::int32_t x = 0; x < rect.width; ++x) {
                const auto rgb = [](std::span<const std::byte> frame,
                                    std::size_t offset, PixelFormat format) {
                    if (format == PixelFormat::rgb565) {
                        std::uint16_t packed = 0;
                        std::memcpy(&packed, frame.data() + offset, sizeof(packed));
                        const auto expanded = expand_rgb565(packed);
                        return std::array<std::uint8_t, 3>{
                            static_cast<std::uint8_t>(expanded >> 16U),
                            static_cast<std::uint8_t>(expanded >> 8U),
                            static_cast<std::uint8_t>(expanded)};
                    }
                    const auto red_index = format == PixelFormat::rgba8888 ? 0U : 2U;
                    const auto blue_index = format == PixelFormat::rgba8888 ? 2U : 0U;
                    return std::array<std::uint8_t, 3>{
                        std::to_integer<std::uint8_t>(frame[offset + red_index]),
                        std::to_integer<std::uint8_t>(frame[offset + 1U]),
                        std::to_integer<std::uint8_t>(frame[offset + blue_index])};
                };
                // Compare visible colour independent of source encoding;
                // alpha/X metadata cannot masquerade as committed ink.
                if (rgb(candidate, candidate_offset, candidate_format) !=
                    rgb(baseline, baseline_offset, baseline_format))
                    ++region_changes;
                candidate_offset += candidate_bpp;
                baseline_offset += baseline_bpp;
            }
        }
        const auto area = static_cast<std::size_t>(rect.width) * rect.height;
        const auto threshold = std::clamp<std::size_t>(area / 64U, 1U, 3U);
        if (region_changes >= threshold) ++changed_regions;
        changed_pixels += region_changes;
    }
    // Require coverage along most of the path, not merely unrelated damage at
    // one point. Seventy percent tolerates app smoothing/coordinate rounding
    // while preventing a partially rendered tail from retiring the overlay.
    const auto required_regions = (regions.size() * 7U + 9U) / 10U;
    if (changed_regions < required_regions ||
        changed_pixels < std::max<std::size_t>(2U, required_regions))
        return false;
    automatic_frame_time_ns_ = frame_time_ns;
    automatic_frame_ready_ns_ = now_ns;
    return true;
}

std::vector<Rect> InkOverlay::pending_damage(std::uint32_t width,
                                             std::uint32_t height) const {
    constexpr std::uint32_t tile = 32;
    const auto columns = (width + tile - 1U) / tile;
    const auto rows = (height + tile - 1U) / tile;
    std::vector<std::uint8_t> touched(static_cast<std::size_t>(columns) * rows);
    for (const auto& rect : probe_regions(width, height)) {
        const auto first_x = static_cast<std::uint32_t>(rect.x) / tile;
        const auto first_y = static_cast<std::uint32_t>(rect.y) / tile;
        const auto last_x = static_cast<std::uint32_t>(rect.x + rect.width - 1) / tile;
        const auto last_y = static_cast<std::uint32_t>(rect.y + rect.height - 1) / tile;
        for (auto y = first_y; y <= last_y; ++y)
            for (auto x = first_x; x <= last_x; ++x)
                touched[static_cast<std::size_t>(y) * columns + x] = 1;
    }
    // Convert the fixed bitmap into row runs, then extend identical runs
    // vertically. This keeps stroke-end cleanup linear in stroke length; a
    // direct normalize of thousands of overlapping sample boxes is quadratic.
    std::vector<Rect> result;
    for (std::uint32_t y = 0; y < rows; ++y) {
        std::uint32_t x = 0;
        while (x < columns) {
            while (x < columns && !touched[static_cast<std::size_t>(y) * columns + x]) ++x;
            if (x == columns) break;
            const auto start = x;
            while (x < columns && touched[static_cast<std::size_t>(y) * columns + x]) ++x;
            const auto left = start * tile;
            const auto top = y * tile;
            Rect run{static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
                     static_cast<std::int32_t>(std::min(width, x * tile) - left),
                     static_cast<std::int32_t>(std::min(height, top + tile) - top)};
            const auto previous = std::find_if(result.begin(), result.end(), [&](const Rect& item) {
                return item.x == run.x && item.width == run.width &&
                       item.y + item.height == run.y;
            });
            if (previous == result.end()) result.push_back(run);
            else previous->height += run.height;
        }
    }
    if (result.size() <= kMaxDamageRects) return result;
    return normalize_damage(result, static_cast<std::int32_t>(width),
                            static_cast<std::int32_t>(height));
}

std::vector<InkEventWire> InkOverlay::reconcile(std::uint64_t frame_time_ns,
                                                std::uint32_t hints,
                                                std::uint64_t now_ns) {
    if (now_ns == 0) now_ns = frame_time_ns;
    const auto fallback = fallback_wait_ns(now_ns);
    const bool timed_fallback = frame_gate_enabled() && fallback && *fallback == 0;
    while (!strokes_.empty()) {
        const auto& stroke = strokes_.front();
        const auto end = stroke.end_time_ns;
        if (end == 0) break;
        const bool explicit_commit = explicit_commit_covers(stroke) &&
                                     frame_time_ns >= committed_frame_ready_ns_ &&
                                     (hints & hint_stroke_committed) != 0;
        const bool automatic_commit = automatic_commit_covers(stroke) &&
                                      frame_time_ns >= automatic_frame_time_ns_;
        const bool legacy_timestamp = !frame_gate_enabled() &&
                                      (hints & hint_stroke_committed) != 0 &&
                                      frame_time_ns >= end &&
                                      frame_time_ns - end >= commit_grace_ns_;
        if (!explicit_commit && !automatic_commit && !legacy_timestamp && !timed_fallback)
            break;
        segment_count_ -= strokes_.front().segments.size();
        strokes_.pop_front();
    }
    std::vector<InkEventWire> result;
    result.reserve(pending_segments());
    for (const auto& stroke : strokes_)
        result.insert(result.end(), stroke.segments.begin(), stroke.segments.end());
    return result;
}

void InkOverlay::clear() noexcept {
    strokes_.clear();
    segment_count_ = 0;
    committed_sample_time_ns_ = 0;
    committed_frame_ready_ns_ = 0;
    automatic_frame_time_ns_ = 0;
    automatic_frame_ready_ns_ = 0;
    explicit_frame_commits_ = false;
    automatic_frame_commits_ = false;
}

std::size_t InkOverlay::pending_segments() const noexcept {
    return segment_count_;
}

void InkOverlay::enforce_limit() {
    while (segment_count_ > maximum_segments_ && !strokes_.empty()) {
        if (strokes_.size() > 1 || strokes_.front().end_time_ns != 0) {
            segment_count_ -= strokes_.front().segments.size();
            strokes_.pop_front();
        } else if (!strokes_.front().segments.empty()) {
            strokes_.front().segments.erase(strokes_.front().segments.begin());
            --segment_count_;
        } else {
            strokes_.pop_front();
        }
    }
}
} // namespace rm::android
