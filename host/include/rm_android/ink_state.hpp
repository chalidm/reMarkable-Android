// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"
#include "rm_android/ink_protocol.hpp"
#include "rm_android/input_transform.hpp"

#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rm::android {

// The host prediction is additive black ink. Let Android receive every tool
// event unchanged, but never paint that prediction for the marker's eraser
// end: the foreground app's real erase frame remains the only visual result.
[[nodiscard]] constexpr bool speculative_ink_contact(bool touching,
                                                      bool eraser) noexcept {
    return touching && !eraser;
}

struct InkSegment {
    Point from;
    Point to;
    std::uint16_t pressure{};
    std::uint16_t width_px{};
    std::uint64_t event_time_ns{};
};

enum class PenRefreshGestureAction {
    none,
    refresh,
    open_quick_mode,
};

// Classifies the marker gesture only after BTN_TOUCH is released. Deferring
// the action is what makes a short tap and a deliberate hold unambiguous;
// displayd's independent finger observer is deliberately outside this path.
// A long moving stroke remains a refresh rather than unexpectedly opening UI.
class PenRefreshGesture {
public:
    explicit PenRefreshGesture(std::uint64_t long_press_ns = 650'000'000ULL,
                               std::int32_t movement_slop_px = 24) noexcept;
    [[nodiscard]] PenRefreshGestureAction update(
        bool touching, Point point, std::uint64_t event_time_ns) noexcept;
    // Enabling the mode during an existing contact must not classify that
    // partial gesture. It remains suppressed until the marker is lifted.
    void reset(bool suppress_until_lift = false) noexcept;

private:
    std::uint64_t long_press_ns_;
    std::int64_t movement_slop_sq_;
    std::uint64_t down_time_ns_{};
    Point origin_{};
    std::int64_t maximum_distance_sq_{};
    bool active_{};
    bool suppress_until_lift_{};
};

class InkState {
public:
    void enable(Rect surface, std::uint32_t rgba, std::uint16_t base_width);
    void disable();
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] std::optional<InkSegment> sample(Point point, std::uint16_t pressure,
                                                   bool touching, std::uint64_t event_time_ns);
    void end_stroke(std::uint64_t final_event_time_ns);
    void frame_committed(std::uint64_t frame_time_ns, std::uint32_t hints);
    [[nodiscard]] bool overlay_pending() const noexcept { return overlay_pending_; }
    [[nodiscard]] const std::vector<Rect>& dirty_regions() const noexcept { return dirty_regions_; }

private:
    bool enabled_{};
    bool touching_{};
    bool overlay_pending_{};
    Rect surface_{};
    std::uint32_t rgba_{0xff000000U};
    std::uint16_t base_width_{3};
    std::optional<Point> last_point_;
    std::uint64_t stroke_end_ns_{};
    std::vector<Rect> dirty_regions_;
};

// Ownership and fail-closed lifetime for the control side of rm-inkd. A zero
// lease keeps the legacy in-repo clients' explicit enable/disable contract;
// automatic, foreground-dependent clients use a short renewable lease so a
// dead Android service cannot leave predictive ink enabled in another app.
class InkLease {
public:
    void activate(std::string owner, std::uint64_t lease_ms,
                  std::uint64_t now_ns) noexcept;
    [[nodiscard]] bool renew(std::string_view owner, std::uint64_t lease_ms,
                             std::uint64_t now_ns) noexcept;
    [[nodiscard]] bool owned_by(std::string_view owner) const noexcept;
    [[nodiscard]] bool expired(std::uint64_t now_ns) const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> deadline_ns() const noexcept;
    [[nodiscard]] const std::string& owner() const noexcept { return owner_; }
    void clear() noexcept;

private:
    static std::uint64_t deadline(std::uint64_t lease_ms,
                                  std::uint64_t now_ns) noexcept;
    std::string owner_;
    std::uint64_t deadline_ns_{};
};

// Retains host-rendered pen strokes until an Android frame known to be newer
// than the completed stroke arrives. This prevents a lagging SurfaceFlinger
// frame from erasing the low-latency overlay while the pen is still moving.
class InkOverlay {
public:
    explicit InkOverlay(std::uint64_t commit_grace_ns = 50'000'000,
                        // Long writing sessions with a generous commit window
                        // keep many strokes pending; dropping the oldest ones
                        // silently abandons ink that is still on the panel.
                        std::size_t maximum_segments = 32768,
                        std::uint64_t explicit_commit_wait_ns = 250'000'000,
                        std::uint64_t commit_clock_slack_ns = 2'000'000);
    void accept(const InkEventWire& event);
    [[nodiscard]] std::vector<InkEventWire> reconcile(std::uint64_t frame_time_ns,
                                                       std::uint32_t hints,
                                                       std::uint64_t now_ns = 0);
    enum class FrameAction {
        present,
        hold,
        wait_for_commit,
    };
    struct FrameGate {
        FrameAction action{FrameAction::present};
        // Meaningful for wait_for_commit. The caller may release its newest
        // held frame after this bounded safety interval if the app disappears
        // before publishing a watermark.
        std::uint64_t wait_ns{};
    };
    [[nodiscard]] FrameGate gate_frame(std::uint64_t frame_time_ns,
                                       std::uint32_t hints,
                                       std::uint64_t now_ns) const noexcept;
    // If all completed strokes are covered by an explicit app watermark,
    // returns the earliest HWC frame timestamp that can contain that draw.
    [[nodiscard]] std::optional<std::uint64_t> committed_frame_floor() const noexcept;
    // Bounded fallback used only after pen-up. An active stroke intentionally
    // has no release deadline: intermediate Android frames must not contend
    // with predictive ink for the single Quill owner.
    [[nodiscard]] std::optional<std::uint64_t> fallback_wait_ns(
        std::uint64_t now_ns) const noexcept;
    // Tests whether a post-lift SurfaceFlinger frame contains the app-rendered
    // counterpart of the speculative stroke. Both inputs are complete frames;
    // padded candidate rows are supported. Successful observation publishes
    // the frame as the automatic commit floor used by gate_frame/reconcile.
    [[nodiscard]] bool observe_automatic_frame(
        std::span<const std::byte> candidate, std::uint32_t candidate_stride,
        std::span<const std::byte> baseline, std::uint32_t baseline_stride,
        std::uint64_t frame_time_ns, std::uint64_t now_ns,
        std::uint32_t width = kDisplayWidth,
        std::uint32_t height = kDisplayHeight,
        PixelFormat candidate_format = PixelFormat::xrgb8888,
        PixelFormat baseline_format = PixelFormat::xrgb8888) noexcept;
    // Every pixel touched by speculative ink must be rewritten from the app
    // frame when the overlay is retired, even when the app's own damage is a
    // narrower anti-aliased stroke.
    [[nodiscard]] std::vector<Rect> pending_damage(
        std::uint32_t width = kDisplayWidth,
        std::uint32_t height = kDisplayHeight) const;
    [[nodiscard]] std::size_t pending_segments() const noexcept;
    [[nodiscard]] std::size_t pending_strokes() const noexcept { return strokes_.size(); }
    [[nodiscard]] bool stroke_active() const noexcept;
    [[nodiscard]] bool explicit_frame_commits() const noexcept {
        return explicit_frame_commits_;
    }
    [[nodiscard]] bool automatic_frame_commits() const noexcept {
        return automatic_frame_commits_;
    }
    [[nodiscard]] bool frame_gate_enabled() const noexcept {
        return explicit_frame_commits_ || automatic_frame_commits_;
    }
    [[nodiscard]] std::uint64_t committed_sample_time_ns() const noexcept {
        return committed_sample_time_ns_;
    }
    void clear() noexcept;

private:
    struct Stroke {
        std::vector<InkEventWire> segments;
        std::uint64_t begin_time_ns{};
        std::uint64_t end_time_ns{};
        std::uint64_t end_observed_time_ns{};
    };
    [[nodiscard]] bool explicit_commit_covers(const Stroke& stroke) const noexcept;
    [[nodiscard]] bool automatic_commit_covers(const Stroke& stroke) const noexcept;
    [[nodiscard]] bool frame_explicitly_commits(std::uint64_t frame_time_ns,
                                                std::uint32_t hints) const noexcept;
    [[nodiscard]] std::vector<Rect> probe_regions(std::uint32_t width,
                                                  std::uint32_t height) const;
    void enforce_limit();

    std::deque<Stroke> strokes_;
    // Running total of the segments held in strokes_. enforce_limit() runs on
    // every accepted segment, so recomputing this by walking the deque made
    // the cost of a segment grow with the backlog: writing a long sentence
    // became measurably choppier towards its end.
    std::size_t segment_count_{};
    std::uint64_t commit_grace_ns_;
    std::size_t maximum_segments_;
    std::uint64_t explicit_commit_wait_ns_;
    std::uint64_t commit_clock_slack_ns_;
    std::uint64_t committed_sample_time_ns_{};
    std::uint64_t committed_frame_ready_ns_{};
    std::uint64_t automatic_frame_time_ns_{};
    std::uint64_t automatic_frame_ready_ns_{};
    bool explicit_frame_commits_{};
    bool automatic_frame_commits_{};
};

} // namespace rm::android
