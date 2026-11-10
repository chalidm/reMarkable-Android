// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

// DirectTransportHealth is published straight through from the frame server;
// this is the only dependency metrics has on the transport, and the transport
// does not depend on metrics.
#include "rm_android/frame_transport.hpp"

#include <atomic>
#include <array>
#include <cstdint>
#include <mutex>
#include <string>

namespace rm::android {

struct FrameMetricSample {
    bool direct{};
    bool deferred{};
    std::uint64_t damage_rects{};
    std::uint64_t damage_pixels{};
    // The guest's damage hint as it reached the differ, before diffing. The
    // gap between hintedPixels and damagePixels is the pointless part of the
    // per-frame uncached walk, and therefore the case for tightening guest
    // damage rather than optimising the walk further.
    std::uint64_t hinted_rects{};
    std::uint64_t hinted_pixels{};
    std::uint64_t guest_to_host_ns{};
    std::uint64_t acquire_wait_ns{};
    std::uint64_t guest_copy_ns{};
    std::uint64_t diff_ns{};
    std::uint64_t backend_ns{};
    std::uint64_t total_ns{};
};

struct BackendMetricSnapshot {
    std::uint64_t updates{};
    std::uint64_t input_rects{};
    std::uint64_t submitted_rects{};
    std::uint64_t copied_pixels{};
    std::uint64_t copy_ns{};
    std::uint64_t submit_ns{};
};

struct TransportMetricSample {
    bool direct{};
    bool metadata_dropped{};
    bool fence_deferred{};
    std::uint64_t dma_sync_start_ns{};
    std::uint64_t mapping_ns{};
    std::uint64_t cpu_prep_ns{};
    std::uint64_t consume_ns{};
    std::uint64_t cpu_fini_ns{};
    std::uint64_t dma_sync_end_ns{};
    std::uint64_t acknowledgement_ns{};
    std::uint64_t packet_to_ack_ns{};
    std::uint64_t post_ack_ns{};
};

enum class FullSceneGateOutcome : std::uint8_t {
    identical,
    admitted,
    small_partial,
    already_scheduled,
    returned_to_glass,
};

class PerformanceMetrics {
public:
    void record_frame(const FrameMetricSample& sample) noexcept;
    // Color #6 compares complete panel-visible RGB scenes. Record every
    // comparison even when it deliberately produces no panel job, so an idle
    // flash investigation can distinguish exact equality, ignored alpha/X
    // churn, and a small RGB change presented from exact tile damage.
    void record_full_scene_gate(std::uint64_t rgb_changed_pixels,
                                std::uint64_t ignored_byte_changed_pixels,
                                std::uint8_t maximum_rgb_delta,
                                FullSceneGateOutcome outcome) noexcept;
    void record_transport(const TransportMetricSample& sample) noexcept;
    void set_direct_transport_health(const DirectTransportHealth& health) noexcept;
    // One routine exact audit completed. `tiles`/`pixels` are what it found
    // changed in areas the producer never declared - the omissions the audit
    // exists to catch, and the only measure of whether it earns its cost.
    void record_audit_frame(std::uint64_t tiles, std::uint64_t pixels) noexcept;
    // A full-refresh that had to repair its own source first. Kept separate:
    // this is not a routine audit, it is the safety net in front of a
    // whole-panel waveform.
    void record_pre_refresh_repair(std::uint64_t pixels) noexcept;
    // Attribution for one completed whole-panel refresh, indexed by
    // FullRefreshCause. Reported so the flash rate can be explained rather
    // than assumed.
    void record_full_refresh_cause(std::uint8_t cause) noexcept;
    void record_cleanup_method(std::uint8_t requested,
                               std::uint8_t applied) noexcept;
    void record_panel_regions(std::uint64_t content_pixels,
                              std::uint64_t strip_pixels,
                              bool reader_candidate) noexcept;
    void set_reader_refresh(bool enabled, std::uint32_t refresh_pages,
                            std::uint32_t pages_since_clean,
                            std::uint32_t candidate_presents,
                            bool pending) noexcept;
    // An exact repair refused because a gesture was in progress. It is
    // re-armed, not dropped.
    void record_exact_repair_deferred_for_motion() noexcept;
    // A frame that took the copy-only motion path rather than a full compare.
    void record_motion_accept_damage() noexcept;
    void record_ink(std::uint64_t segments, std::uint64_t batching_wait_ns,
                    std::uint64_t backend_ns, std::uint64_t dispatch_age_ns,
                    bool first_segment_immediate) noexcept;
    void record_ink_input(std::uint64_t gap_ns, std::uint64_t delivery_ns) noexcept;
    void record_ink_stroke(std::uint64_t maximum_gap_ns, std::uint64_t duration_ns,
                           std::uint64_t segments) noexcept;
    void record_ink_commit(std::uint64_t draw_ns, std::uint64_t transport_ns,
                           std::uint64_t samples) noexcept;
    void record_ink_frame_held(bool active_stroke) noexcept;
    void record_ink_release(bool explicit_commit) noexcept;
    void record_ink_automatic_match() noexcept;
    void record_full_refresh(bool automatic) noexcept;
    void record_refresh_deferred_for_ink() noexcept;
    void record_motion_entry(std::uint64_t drag_to_admission_ns = 0) noexcept;
    void record_motion_fast_frame() noexcept;
    void record_motion_skip() noexcept;
    void record_motion_exit() noexcept;
    void record_motion_repaint_request() noexcept;
    void record_motion_touch_entry() noexcept;
    void record_motion_absorbed_repair() noexcept;
    void set_motion_ghost_debt_threshold(std::uint64_t threshold_pixels) noexcept;
    void record_motion_quality_settle(std::uint64_t ghost_debt_pixels = 0,
                                      bool full_refresh = false) noexcept;
    void record_exact_repair() noexcept;
    void record_admission_lock_wait(std::uint64_t wait_ns) noexcept;
    void set_backend(const BackendMetricSnapshot& snapshot) noexcept;
    void set_panel_queue(bool executing, bool pending, bool failed,
                         std::uint64_t enqueued, std::uint64_t replaced,
                         std::uint64_t completed,
                         std::uint64_t canceled = 0,
                         std::uint64_t executing_sequence = 0,
                         std::uint64_t pending_sequence = 0,
                         std::uint64_t completed_sequence = 0,
                         std::uint64_t last_wait_ns = 0,
                         std::uint64_t maximum_wait_ns = 0,
                         std::uint64_t last_execution_ns = 0,
                         std::uint64_t maximum_execution_ns = 0,
                         std::uint64_t interaction_generation = 0,
                         bool interaction_active = false,
                         bool executing_terminal = false,
                         bool pending_terminal = false) noexcept;

    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] bool write_json(const std::string& path, std::string& error) const;

private:
    struct Timing {
        static constexpr std::size_t recent_capacity = 256;
        std::atomic<std::uint64_t> count{};
        std::atomic<std::uint64_t> total{};
        std::atomic<std::uint64_t> maximum{};
        mutable std::mutex recent_mutex;
        std::array<std::uint64_t, recent_capacity> recent{};
        std::size_t recent_count{};
        std::size_t recent_cursor{};
    };

    static void record(Timing& timing, std::uint64_t value) noexcept;
    static std::string timing_json(const Timing& timing);

    std::atomic<std::uint64_t> frames_{};
    std::atomic<std::uint64_t> direct_frames_{};
    std::atomic<std::uint64_t> staging_frames_{};
    std::atomic<std::uint64_t> deferred_frames_{};
    std::atomic<std::uint64_t> damage_rects_{};
    std::atomic<std::uint64_t> hinted_rects_{};
    std::atomic<std::uint64_t> hinted_pixels_{};
    std::atomic<std::uint64_t> damage_pixels_{};
    std::atomic<std::uint64_t> full_scene_compares_{};
    std::atomic<std::uint64_t> full_scene_identical_{};
    std::atomic<std::uint64_t> full_scene_small_partial_{};
    std::atomic<std::uint64_t> full_scene_already_scheduled_{};
    std::atomic<std::uint64_t> full_scene_returned_to_glass_{};
    std::atomic<std::uint64_t> full_scene_admitted_{};
    std::atomic<std::uint64_t> full_scene_rgb_changed_pixels_{};
    std::atomic<std::uint64_t> full_scene_ignored_byte_changed_pixels_{};
    std::atomic<std::uint64_t> full_scene_maximum_rgb_delta_{};
    Timing guest_to_host_;
    Timing acquire_wait_;
    Timing guest_copy_;
    Timing diff_;
    Timing backend_;
    Timing total_;

    std::atomic<std::uint64_t> transport_direct_{};
    std::atomic<std::uint64_t> transport_staging_{};
    std::atomic<std::uint64_t> transport_metadata_dropped_{};
    std::atomic<std::uint64_t> transport_fence_deferred_{};
    // Direct-path health, published from FrameServer rather than accumulated
    // per frame: a stuck exporter is a state, not an event.
    std::atomic<std::uint64_t> transport_dma_sync_timeouts_{};
    std::atomic<std::uint64_t> transport_cleanup_deferrals_{};
    std::atomic<std::uint64_t> transport_direct_quarantines_{};
    std::atomic<std::uint64_t> transport_cleanup_maximum_age_ns_{};
    std::atomic<std::uint64_t> transport_direct_recoveries_{};
    std::atomic<bool> transport_direct_quarantined_{};
    std::atomic<std::uint64_t> audit_frames_{};
    std::atomic<std::uint64_t> audit_frames_with_corrections_{};
    std::atomic<std::uint64_t> audit_corrected_tiles_{};
    std::atomic<std::uint64_t> audit_corrected_pixels_{};
    std::atomic<std::uint64_t> pre_refresh_repairs_{};
    std::atomic<std::uint64_t> pre_refresh_repaired_pixels_{};
    static constexpr std::size_t kFullRefreshCauseCount = 10;
    std::array<std::atomic<std::uint64_t>, kFullRefreshCauseCount> full_refresh_causes_{};
    static constexpr std::size_t kCleanupMethodCount = 4;
    std::array<std::atomic<std::uint64_t>, kCleanupMethodCount>
        requested_cleanup_methods_{};
    std::array<std::atomic<std::uint64_t>, kCleanupMethodCount>
        applied_cleanup_methods_{};
    std::atomic<std::uint64_t> cleanup_fallbacks_{};
    std::atomic<std::uint64_t> panel_content_pixels_{};
    std::atomic<std::uint64_t> panel_strip_pixels_{};
    std::atomic<std::uint64_t> reader_candidate_completions_{};
    std::atomic<std::uint64_t> reader_enabled_{};
    std::atomic<std::uint64_t> reader_refresh_pages_{};
    std::atomic<std::uint64_t> reader_pages_since_clean_{};
    std::atomic<std::uint64_t> reader_candidate_presents_{};
    std::atomic<std::uint64_t> reader_pending_{};
    std::atomic<std::uint64_t> exact_repairs_deferred_for_motion_{};
    std::atomic<std::uint64_t> motion_frames_using_accept_damage_{};
    Timing transport_dma_sync_start_;
    Timing transport_mapping_;
    Timing transport_cpu_prep_;
    Timing transport_consume_;
    Timing transport_cpu_fini_;
    Timing transport_dma_sync_end_;
    Timing transport_acknowledgement_;
    Timing transport_packet_to_ack_;
    Timing transport_post_ack_;

    std::atomic<std::uint64_t> ink_batches_{};
    std::atomic<std::uint64_t> ink_segments_{};
    std::atomic<std::uint64_t> ink_immediate_{};
    Timing ink_batch_wait_;
    Timing ink_backend_;
    Timing ink_dispatch_age_;
    Timing ink_input_gap_;
    Timing ink_input_delivery_;
    Timing ink_stroke_max_gap_;
    Timing ink_stroke_duration_;
    Timing ink_app_draw_;
    Timing ink_commit_transport_;
    std::atomic<std::uint64_t> ink_strokes_{};
    std::atomic<std::uint64_t> ink_stroke_segments_{};
    std::atomic<std::uint64_t> ink_app_commits_{};
    std::atomic<std::uint64_t> ink_app_committed_samples_{};
    std::atomic<std::uint64_t> ink_frames_held_active_{};
    std::atomic<std::uint64_t> ink_frames_waiting_commit_{};
    std::atomic<std::uint64_t> ink_explicit_releases_{};
    std::atomic<std::uint64_t> ink_automatic_matches_{};
    std::atomic<std::uint64_t> ink_fallback_releases_{};

    std::atomic<std::uint64_t> automatic_full_refreshes_{};
    std::atomic<std::uint64_t> other_full_refreshes_{};
    std::atomic<std::uint64_t> refreshes_deferred_for_ink_{};

    std::atomic<std::uint64_t> motion_active_{};
    std::atomic<std::uint64_t> motion_entries_{};
    std::atomic<std::uint64_t> motion_fast_frames_{};
    std::atomic<std::uint64_t> motion_skipped_{};
    std::atomic<std::uint64_t> motion_exits_{};
    std::atomic<std::uint64_t> motion_repaint_requests_{};
    std::atomic<std::uint64_t> motion_touch_entries_{};
    std::atomic<std::uint64_t> motion_absorbed_repairs_{};
    std::atomic<std::uint64_t> motion_quality_settles_{};
    std::atomic<std::uint64_t> motion_bounded_settles_{};
    std::atomic<std::uint64_t> motion_ghost_debt_flashes_{};
    std::atomic<std::uint64_t> motion_ghost_debt_threshold_pixels_{};
    std::atomic<std::uint64_t> motion_last_ghost_debt_pixels_{};
    std::atomic<std::uint64_t> exact_repairs_{};
    Timing motion_drag_to_admission_;
    Timing admission_lock_wait_;

    std::atomic<std::uint64_t> backend_updates_{};
    std::atomic<std::uint64_t> backend_input_rects_{};
    std::atomic<std::uint64_t> backend_submitted_rects_{};
    std::atomic<std::uint64_t> backend_copied_pixels_{};
    std::atomic<std::uint64_t> backend_copy_ns_{};
    std::atomic<std::uint64_t> backend_submit_ns_{};
    std::atomic<std::uint64_t> panel_executing_{};
    std::atomic<std::uint64_t> panel_pending_{};
    std::atomic<std::uint64_t> panel_failed_{};
    std::atomic<std::uint64_t> panel_enqueued_{};
    std::atomic<std::uint64_t> panel_replaced_{};
    std::atomic<std::uint64_t> panel_completed_{};
    std::atomic<std::uint64_t> panel_canceled_{};
    std::atomic<std::uint64_t> panel_executing_sequence_{};
    std::atomic<std::uint64_t> panel_pending_sequence_{};
    std::atomic<std::uint64_t> panel_completed_sequence_{};
    std::atomic<std::uint64_t> panel_last_wait_ns_{};
    std::atomic<std::uint64_t> panel_maximum_wait_ns_{};
    std::atomic<std::uint64_t> panel_last_execution_ns_{};
    std::atomic<std::uint64_t> panel_maximum_execution_ns_{};
    std::atomic<std::uint64_t> panel_interaction_generation_{};
    std::atomic<std::uint64_t> panel_interaction_active_{};
    std::atomic<std::uint64_t> panel_executing_terminal_{};
    std::atomic<std::uint64_t> panel_pending_terminal_{};
};

} // namespace rm::android
