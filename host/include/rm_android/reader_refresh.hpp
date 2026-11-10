// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace rm::android {

struct ReaderRefreshConfig {
    // A page candidate must replace most of the application band. System
    // strips are excluded before this threshold is evaluated.
    std::uint64_t minimum_content_pixels{
        static_cast<std::uint64_t>(kDisplayWidth) *
        (kDisplayHeight - kStatusBarHeight - kNavigationBarHeight) * 60U / 100U};
    // The exact endpoint uses the same trailing quiet proof as activity clean.
    std::uint64_t quiet_ns{600'000'000ULL};
    // Large renderer stages from one interaction can both reach Quill. A new
    // interaction generation is always distinct; otherwise require this gap
    // so an automatic page turn can still be counted without treating a burst
    // of loading frames as several pages.
    std::uint64_t generationless_page_gap_ns{750'000'000ULL};
};

// Counts only large content snapshots which entered the panel owner's active
// slot. Frames replaced in the pending mailbox never reach this ledger and
// therefore cannot manufacture pigment debt.
class ReaderRefreshLedger {
public:
    explicit ReaderRefreshLedger(ReaderRefreshConfig config = {}) noexcept
        : config_(config) {}

    void begin(std::uint32_t refresh_pages, std::uint64_t generation,
               std::uint64_t after_enqueue_ns = 0) noexcept {
        enabled_pages_ = std::min<std::uint32_t>(refresh_pages, 20U);
        generation_ = generation;
        after_enqueue_ns_ = after_enqueue_ns;
        pages_since_clean_ = 0;
        candidate_presents_ = 0;
        last_candidate_ns_ = 0;
        last_interaction_generation_ = 0;
        baseline_ready_ = false;
        pending_ = false;
    }

    void cancel() noexcept { begin(0, 0, 0); }

    [[nodiscard]] bool observe_candidate(
        std::uint64_t content_pixels, std::uint64_t completed_ns,
        std::uint64_t enqueued_ns, std::uint64_t interaction_generation) noexcept {
        if (!enabled() || pending_ || enqueued_ns <= after_enqueue_ns_ ||
            content_pixels < config_.minimum_content_pixels)
            return false;
        if (candidate_presents_ != std::numeric_limits<std::uint32_t>::max())
            ++candidate_presents_;

        if (!baseline_ready_) {
            baseline_ready_ = true;
            last_candidate_ns_ = completed_ns;
            last_interaction_generation_ = interaction_generation;
            return false;
        }

        const bool new_interaction = interaction_generation != 0 &&
            interaction_generation != last_interaction_generation_;
        const bool generationless_gap = completed_ns >= last_candidate_ns_ &&
            completed_ns - last_candidate_ns_ >=
                config_.generationless_page_gap_ns;
        // Repeated large frames from one page extend the endpoint quiet time
        // but count once. The time fallback covers automatic page turns which
        // have no physical input generation.
        last_candidate_ns_ = std::max(last_candidate_ns_, completed_ns);
        if (interaction_generation != 0)
            last_interaction_generation_ = interaction_generation;
        if (!new_interaction && !generationless_gap) return false;
        if (pages_since_clean_ != std::numeric_limits<std::uint32_t>::max())
            ++pages_since_clean_;
        return due();
    }

    [[nodiscard]] bool settled(std::uint64_t now_ns, bool input_active,
                               bool panel_busy,
                               bool frame_in_flight = false) const noexcept {
        return due() && !pending_ && !input_active && !panel_busy &&
               !frame_in_flight && last_candidate_ns_ != 0 &&
               now_ns >= last_candidate_ns_ &&
               now_ns - last_candidate_ns_ >= config_.quiet_ns;
    }

    void mark_pending() noexcept {
        if (due()) pending_ = true;
    }

    [[nodiscard]] bool revoke_pending_cleanup() noexcept {
        if (!pending_) return false;
        pending_ = false;
        return true;
    }

    // Any successfully completed whole-panel cleanup establishes an exact
    // reader baseline and pays all page debt, including an activity-owned clean
    // which won arbitration over a simultaneously due reader request.
    void record_clean(
        std::uint64_t completed_ns,
        std::uint64_t enqueued_ns =
            std::numeric_limits<std::uint64_t>::max()) noexcept {
        if (!enabled() || enqueued_ns <= after_enqueue_ns_) return;
        pages_since_clean_ = 0;
        baseline_ready_ = true;
        pending_ = false;
        last_candidate_ns_ = completed_ns;
    }

    [[nodiscard]] bool enabled() const noexcept { return enabled_pages_ != 0; }
    [[nodiscard]] bool due() const noexcept {
        return enabled() && pages_since_clean_ >= enabled_pages_;
    }
    [[nodiscard]] bool pending() const noexcept { return pending_; }
    [[nodiscard]] bool baseline_ready() const noexcept { return baseline_ready_; }
    [[nodiscard]] std::uint32_t refresh_pages() const noexcept {
        return enabled_pages_;
    }
    [[nodiscard]] std::uint32_t pages_since_clean() const noexcept {
        return pages_since_clean_;
    }
    [[nodiscard]] std::uint32_t candidate_presents() const noexcept {
        return candidate_presents_;
    }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t last_candidate_ns() const noexcept {
        return last_candidate_ns_;
    }
    [[nodiscard]] std::uint64_t minimum_content_pixels() const noexcept {
        return config_.minimum_content_pixels;
    }

private:
    ReaderRefreshConfig config_;
    std::uint64_t generation_{};
    std::uint64_t after_enqueue_ns_{};
    std::uint64_t last_candidate_ns_{};
    std::uint64_t last_interaction_generation_{};
    std::uint32_t enabled_pages_{};
    std::uint32_t pages_since_clean_{};
    std::uint32_t candidate_presents_{};
    bool baseline_ready_{};
    bool pending_{};
};

} // namespace rm::android
