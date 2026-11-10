// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/performance_metrics.hpp"

#include "rm_android/frame_protocol.hpp"
#include "rm_android/ink_protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>
#include <unistd.h>

namespace rm::android {

void PerformanceMetrics::record(Timing& timing, std::uint64_t value) noexcept {
    timing.count.fetch_add(1, std::memory_order_relaxed);
    timing.total.fetch_add(value, std::memory_order_relaxed);
    auto maximum = timing.maximum.load(std::memory_order_relaxed);
    while (maximum < value &&
           !timing.maximum.compare_exchange_weak(maximum, value, std::memory_order_relaxed)) {
    }
    std::lock_guard lock(timing.recent_mutex);
    timing.recent[timing.recent_cursor] = value;
    timing.recent_cursor = (timing.recent_cursor + 1U) % Timing::recent_capacity;
    timing.recent_count = std::min(timing.recent_count + 1U, Timing::recent_capacity);
}

void PerformanceMetrics::record_frame(const FrameMetricSample& sample) noexcept {
    frames_.fetch_add(1, std::memory_order_relaxed);
    (sample.direct ? direct_frames_ : staging_frames_).fetch_add(1, std::memory_order_relaxed);
    if (sample.deferred) deferred_frames_.fetch_add(1, std::memory_order_relaxed);
    damage_rects_.fetch_add(sample.damage_rects, std::memory_order_relaxed);
    hinted_rects_.fetch_add(sample.hinted_rects, std::memory_order_relaxed);
    hinted_pixels_.fetch_add(sample.hinted_pixels, std::memory_order_relaxed);
    damage_pixels_.fetch_add(sample.damage_pixels, std::memory_order_relaxed);
    record(guest_to_host_, sample.guest_to_host_ns);
    record(acquire_wait_, sample.acquire_wait_ns);
    record(guest_copy_, sample.guest_copy_ns);
    record(diff_, sample.diff_ns);
    record(backend_, sample.backend_ns);
    record(total_, sample.total_ns);
}

void PerformanceMetrics::record_full_scene_gate(
    std::uint64_t rgb_changed_pixels,
    std::uint64_t ignored_byte_changed_pixels,
    std::uint8_t maximum_rgb_delta,
    FullSceneGateOutcome outcome) noexcept {
    full_scene_compares_.fetch_add(1, std::memory_order_relaxed);
    full_scene_rgb_changed_pixels_.fetch_add(rgb_changed_pixels,
                                             std::memory_order_relaxed);
    full_scene_ignored_byte_changed_pixels_.fetch_add(
        ignored_byte_changed_pixels, std::memory_order_relaxed);
    switch (outcome) {
    case FullSceneGateOutcome::identical:
        full_scene_identical_.fetch_add(1, std::memory_order_relaxed);
        break;
    case FullSceneGateOutcome::small_partial:
        full_scene_small_partial_.fetch_add(1, std::memory_order_relaxed);
        break;
    case FullSceneGateOutcome::already_scheduled:
        full_scene_already_scheduled_.fetch_add(1, std::memory_order_relaxed);
        break;
    case FullSceneGateOutcome::returned_to_glass:
        full_scene_returned_to_glass_.fetch_add(1, std::memory_order_relaxed);
        break;
    case FullSceneGateOutcome::admitted:
        full_scene_admitted_.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    auto maximum = full_scene_maximum_rgb_delta_.load(std::memory_order_relaxed);
    while (maximum < maximum_rgb_delta &&
           !full_scene_maximum_rgb_delta_.compare_exchange_weak(
               maximum, maximum_rgb_delta, std::memory_order_relaxed)) {
    }
}

void PerformanceMetrics::set_direct_transport_health(
    const DirectTransportHealth& health) noexcept {
    transport_dma_sync_timeouts_.store(health.dma_sync_timeouts, std::memory_order_relaxed);
    transport_cleanup_deferrals_.store(health.cleanup_in_flight_deferrals,
                                       std::memory_order_relaxed);
    transport_direct_quarantines_.store(health.direct_quarantines, std::memory_order_relaxed);
    transport_cleanup_maximum_age_ns_.store(health.cleanup_maximum_age_ns,
                                            std::memory_order_relaxed);
    transport_direct_recoveries_.store(health.direct_recoveries, std::memory_order_relaxed);
    transport_direct_quarantined_.store(health.direct_quarantined, std::memory_order_relaxed);
}

void PerformanceMetrics::record_audit_frame(std::uint64_t tiles,
                                            std::uint64_t pixels) noexcept {
    audit_frames_.fetch_add(1, std::memory_order_relaxed);
    if (tiles == 0) return;
    audit_frames_with_corrections_.fetch_add(1, std::memory_order_relaxed);
    audit_corrected_tiles_.fetch_add(tiles, std::memory_order_relaxed);
    audit_corrected_pixels_.fetch_add(pixels, std::memory_order_relaxed);
}

void PerformanceMetrics::record_exact_repair_deferred_for_motion() noexcept {
    exact_repairs_deferred_for_motion_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_accept_damage() noexcept {
    motion_frames_using_accept_damage_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_full_refresh_cause(std::uint8_t cause) noexcept {
    if (cause >= kFullRefreshCauseCount) return;
    full_refresh_causes_[cause].fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_cleanup_method(std::uint8_t requested,
                                               std::uint8_t applied) noexcept {
    if (requested < kCleanupMethodCount)
        requested_cleanup_methods_[requested].fetch_add(1, std::memory_order_relaxed);
    if (applied < kCleanupMethodCount)
        applied_cleanup_methods_[applied].fetch_add(1, std::memory_order_relaxed);
    if (requested != applied)
        cleanup_fallbacks_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_panel_regions(std::uint64_t content_pixels,
                                              std::uint64_t strip_pixels,
                                              bool reader_candidate) noexcept {
    panel_content_pixels_.fetch_add(content_pixels, std::memory_order_relaxed);
    panel_strip_pixels_.fetch_add(strip_pixels, std::memory_order_relaxed);
    if (reader_candidate)
        reader_candidate_completions_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::set_reader_refresh(
    bool enabled, std::uint32_t refresh_pages,
    std::uint32_t pages_since_clean, std::uint32_t candidate_presents,
    bool pending) noexcept {
    reader_enabled_.store(enabled ? 1U : 0U, std::memory_order_relaxed);
    reader_refresh_pages_.store(refresh_pages, std::memory_order_relaxed);
    reader_pages_since_clean_.store(pages_since_clean, std::memory_order_relaxed);
    reader_candidate_presents_.store(candidate_presents, std::memory_order_relaxed);
    reader_pending_.store(pending ? 1U : 0U, std::memory_order_relaxed);
}

void PerformanceMetrics::record_pre_refresh_repair(std::uint64_t pixels) noexcept {
    pre_refresh_repairs_.fetch_add(1, std::memory_order_relaxed);
    pre_refresh_repaired_pixels_.fetch_add(pixels, std::memory_order_relaxed);
}

void PerformanceMetrics::record_transport(const TransportMetricSample& sample) noexcept {
    (sample.direct ? transport_direct_ : transport_staging_)
        .fetch_add(1, std::memory_order_relaxed);
    if (sample.metadata_dropped)
        transport_metadata_dropped_.fetch_add(1, std::memory_order_relaxed);
    if (sample.fence_deferred)
        transport_fence_deferred_.fetch_add(1, std::memory_order_relaxed);
    if (sample.direct) {
        record(transport_dma_sync_start_, sample.dma_sync_start_ns);
        record(transport_mapping_, sample.mapping_ns);
        record(transport_cpu_prep_, sample.cpu_prep_ns);
        record(transport_cpu_fini_, sample.cpu_fini_ns);
        record(transport_dma_sync_end_, sample.dma_sync_end_ns);
    }
    record(transport_consume_, sample.consume_ns);
    record(transport_acknowledgement_, sample.acknowledgement_ns);
    record(transport_packet_to_ack_, sample.packet_to_ack_ns);
    record(transport_post_ack_, sample.post_ack_ns);
}

void PerformanceMetrics::record_ink(std::uint64_t segments,
                                    std::uint64_t batching_wait_ns,
                                    std::uint64_t backend_ns,
                                    std::uint64_t dispatch_age_ns,
                                    bool first_segment_immediate) noexcept {
    ink_batches_.fetch_add(1, std::memory_order_relaxed);
    ink_segments_.fetch_add(segments, std::memory_order_relaxed);
    if (first_segment_immediate) ink_immediate_.fetch_add(1, std::memory_order_relaxed);
    record(ink_batch_wait_, batching_wait_ns);
    record(ink_backend_, backend_ns);
    record(ink_dispatch_age_, dispatch_age_ns);
}

void PerformanceMetrics::record_ink_input(std::uint64_t gap_ns,
                                          std::uint64_t delivery_ns) noexcept {
    if (gap_ns != 0) record(ink_input_gap_, gap_ns);
    record(ink_input_delivery_, delivery_ns);
}

void PerformanceMetrics::record_ink_stroke(std::uint64_t maximum_gap_ns,
                                           std::uint64_t duration_ns,
                                           std::uint64_t segments) noexcept {
    ink_strokes_.fetch_add(1, std::memory_order_relaxed);
    ink_stroke_segments_.fetch_add(segments, std::memory_order_relaxed);
    record(ink_stroke_max_gap_, maximum_gap_ns);
    record(ink_stroke_duration_, duration_ns);
}

void PerformanceMetrics::record_ink_commit(std::uint64_t draw_ns,
                                           std::uint64_t transport_ns,
                                           std::uint64_t samples) noexcept {
    ink_app_commits_.fetch_add(1, std::memory_order_relaxed);
    ink_app_committed_samples_.fetch_add(samples, std::memory_order_relaxed);
    record(ink_app_draw_, draw_ns);
    record(ink_commit_transport_, transport_ns);
}

void PerformanceMetrics::record_ink_frame_held(bool active_stroke) noexcept {
    (active_stroke ? ink_frames_held_active_ : ink_frames_waiting_commit_)
        .fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_ink_release(bool explicit_commit) noexcept {
    (explicit_commit ? ink_explicit_releases_ : ink_fallback_releases_)
        .fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_ink_automatic_match() noexcept {
    ink_automatic_matches_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_full_refresh(bool automatic) noexcept {
    (automatic ? automatic_full_refreshes_ : other_full_refreshes_)
        .fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_refresh_deferred_for_ink() noexcept {
    refreshes_deferred_for_ink_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_entry(std::uint64_t drag_to_admission_ns) noexcept {
    motion_active_.store(1, std::memory_order_relaxed);
    motion_entries_.fetch_add(1, std::memory_order_relaxed);
    record(motion_drag_to_admission_, drag_to_admission_ns);
}

void PerformanceMetrics::record_motion_fast_frame() noexcept {
    motion_fast_frames_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_skip() noexcept {
    motion_skipped_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_exit() noexcept {
    motion_active_.store(0, std::memory_order_relaxed);
    motion_exits_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_repaint_request() noexcept {
    motion_repaint_requests_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_touch_entry() noexcept {
    motion_touch_entries_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_absorbed_repair() noexcept {
    motion_absorbed_repairs_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::set_motion_ghost_debt_threshold(
    std::uint64_t threshold_pixels) noexcept {
    motion_ghost_debt_threshold_pixels_.store(threshold_pixels,
                                              std::memory_order_relaxed);
}

void PerformanceMetrics::record_motion_quality_settle(
    std::uint64_t ghost_debt_pixels, bool full_refresh) noexcept {
    motion_quality_settles_.fetch_add(1, std::memory_order_relaxed);
    (full_refresh ? motion_ghost_debt_flashes_ : motion_bounded_settles_)
        .fetch_add(1, std::memory_order_relaxed);
    motion_last_ghost_debt_pixels_.store(ghost_debt_pixels,
                                         std::memory_order_relaxed);
}

void PerformanceMetrics::record_exact_repair() noexcept {
    exact_repairs_.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMetrics::record_admission_lock_wait(std::uint64_t wait_ns) noexcept {
    record(admission_lock_wait_, wait_ns);
}

void PerformanceMetrics::set_backend(const BackendMetricSnapshot& snapshot) noexcept {
    backend_updates_.store(snapshot.updates, std::memory_order_relaxed);
    backend_input_rects_.store(snapshot.input_rects, std::memory_order_relaxed);
    backend_submitted_rects_.store(snapshot.submitted_rects, std::memory_order_relaxed);
    backend_copied_pixels_.store(snapshot.copied_pixels, std::memory_order_relaxed);
    backend_copy_ns_.store(snapshot.copy_ns, std::memory_order_relaxed);
    backend_submit_ns_.store(snapshot.submit_ns, std::memory_order_relaxed);
}

void PerformanceMetrics::set_panel_queue(bool executing, bool pending, bool failed,
                                         std::uint64_t enqueued,
                                         std::uint64_t replaced,
                                         std::uint64_t completed,
                                         std::uint64_t canceled,
                                         std::uint64_t executing_sequence,
                                         std::uint64_t pending_sequence,
                                         std::uint64_t completed_sequence,
                                         std::uint64_t last_wait_ns,
                                         std::uint64_t maximum_wait_ns,
                                         std::uint64_t last_execution_ns,
                                         std::uint64_t maximum_execution_ns,
                                         std::uint64_t interaction_generation,
                                         bool interaction_active,
                                         bool executing_terminal,
                                         bool pending_terminal) noexcept {
    panel_executing_.store(executing ? 1U : 0U, std::memory_order_relaxed);
    panel_pending_.store(pending ? 1U : 0U, std::memory_order_relaxed);
    panel_failed_.store(failed ? 1U : 0U, std::memory_order_relaxed);
    panel_enqueued_.store(enqueued, std::memory_order_relaxed);
    panel_replaced_.store(replaced, std::memory_order_relaxed);
    panel_completed_.store(completed, std::memory_order_relaxed);
    panel_canceled_.store(canceled, std::memory_order_relaxed);
    panel_executing_sequence_.store(executing_sequence, std::memory_order_relaxed);
    panel_pending_sequence_.store(pending_sequence, std::memory_order_relaxed);
    panel_completed_sequence_.store(completed_sequence, std::memory_order_relaxed);
    panel_last_wait_ns_.store(last_wait_ns, std::memory_order_relaxed);
    panel_maximum_wait_ns_.store(maximum_wait_ns, std::memory_order_relaxed);
    panel_last_execution_ns_.store(last_execution_ns, std::memory_order_relaxed);
    panel_maximum_execution_ns_.store(maximum_execution_ns, std::memory_order_relaxed);
    panel_interaction_generation_.store(interaction_generation, std::memory_order_relaxed);
    panel_interaction_active_.store(interaction_active ? 1U : 0U,
                                    std::memory_order_relaxed);
    panel_executing_terminal_.store(executing_terminal ? 1U : 0U,
                                    std::memory_order_relaxed);
    panel_pending_terminal_.store(pending_terminal ? 1U : 0U,
                                  std::memory_order_relaxed);
}

std::string PerformanceMetrics::timing_json(const Timing& timing) {
    const auto count = timing.count.load(std::memory_order_relaxed);
    const auto total = timing.total.load(std::memory_order_relaxed);
    const auto maximum = timing.maximum.load(std::memory_order_relaxed);
    const auto average = count == 0 ? 0 : total / count;
    std::vector<std::uint64_t> recent;
    {
        std::lock_guard lock(timing.recent_mutex);
        recent.assign(timing.recent.begin(), timing.recent.begin() +
                      static_cast<std::ptrdiff_t>(timing.recent_count));
    }
    std::sort(recent.begin(), recent.end());
    const auto percentile = [&](std::size_t numerator, std::size_t denominator) {
        if (recent.empty()) return std::uint64_t{0};
        const auto rank = (recent.size() * numerator + denominator - 1U) / denominator;
        return recent[std::min(recent.size() - 1U, std::max<std::size_t>(1, rank) - 1U)];
    };
    const auto recent_maximum = recent.empty() ? 0 : recent.back();
    return "{\"count\":" + std::to_string(count) +
           ",\"total\":" + std::to_string(total) +
           ",\"average\":" + std::to_string(average) +
           ",\"maximum\":" + std::to_string(maximum) +
           ",\"recentCount\":" + std::to_string(recent.size()) +
           ",\"recentP50\":" + std::to_string(percentile(50, 100)) +
           ",\"recentP95\":" + std::to_string(percentile(95, 100)) +
           ",\"recentP99\":" + std::to_string(percentile(99, 100)) +
           ",\"recentMaximum\":" + std::to_string(recent_maximum) + "}";
}

std::string PerformanceMetrics::to_json() const {
    std::ostringstream output;
    output << "{\"schemaVersion\":13,\"frameProtocolVersion\":"
           << kFrameProtocolVersion
           << ",\"inkProtocolVersion\":" << kInkProtocolVersion
           << ",\"frames\":{\"received\":" << frames_.load(std::memory_order_relaxed)
           << ",\"direct\":" << direct_frames_.load(std::memory_order_relaxed)
           << ",\"staging\":" << staging_frames_.load(std::memory_order_relaxed)
           << ",\"deferred\":" << deferred_frames_.load(std::memory_order_relaxed)
           << ",\"damageRects\":" << damage_rects_.load(std::memory_order_relaxed)
           << ",\"damagePixels\":" << damage_pixels_.load(std::memory_order_relaxed)
           << ",\"hintedRects\":" << hinted_rects_.load(std::memory_order_relaxed)
           << ",\"hintedPixels\":" << hinted_pixels_.load(std::memory_order_relaxed)
           << "},\"sceneGate\":{\"compares\":"
           << full_scene_compares_.load(std::memory_order_relaxed)
           << ",\"identical\":"
           << full_scene_identical_.load(std::memory_order_relaxed)
           << ",\"idleSmallSuppressed\":0"
           << ",\"smallPartial\":"
           << full_scene_small_partial_.load(std::memory_order_relaxed)
           << ",\"alreadyScheduled\":"
           << full_scene_already_scheduled_.load(std::memory_order_relaxed)
           << ",\"returnedToGlass\":"
           << full_scene_returned_to_glass_.load(std::memory_order_relaxed)
           << ",\"admitted\":"
           << full_scene_admitted_.load(std::memory_order_relaxed)
           << ",\"rgbChangedPixels\":"
           << full_scene_rgb_changed_pixels_.load(std::memory_order_relaxed)
           << ",\"ignoredByteChangedPixels\":"
           << full_scene_ignored_byte_changed_pixels_.load(
                  std::memory_order_relaxed)
           << ",\"maximumRgbDelta\":"
           << full_scene_maximum_rgb_delta_.load(std::memory_order_relaxed)
           << "},\"timingsNs\":{\"guestToHost\":" << timing_json(guest_to_host_)
           << ",\"acquireWait\":" << timing_json(acquire_wait_)
           << ",\"guestCopy\":" << timing_json(guest_copy_)
           << ",\"tileDiff\":" << timing_json(diff_)
           << ",\"backend\":" << timing_json(backend_)
           << ",\"total\":" << timing_json(total_)
           << "},\"transport\":{\"direct\":"
           << transport_direct_.load(std::memory_order_relaxed)
           << ",\"staging\":" << transport_staging_.load(std::memory_order_relaxed)
           << ",\"metadataDropped\":"
           << transport_metadata_dropped_.load(std::memory_order_relaxed)
           << ",\"fenceDeferred\":"
           << transport_fence_deferred_.load(std::memory_order_relaxed)
           << ",\"dmaSyncTimeouts\":"
           << transport_dma_sync_timeouts_.load(std::memory_order_relaxed)
           << ",\"cleanupInFlightDeferrals\":"
           << transport_cleanup_deferrals_.load(std::memory_order_relaxed)
           << ",\"directQuarantines\":"
           << transport_direct_quarantines_.load(std::memory_order_relaxed)
           << ",\"cleanupMaximumAgeNs\":"
           << transport_cleanup_maximum_age_ns_.load(std::memory_order_relaxed)
           << ",\"directRecoveries\":"
           << transport_direct_recoveries_.load(std::memory_order_relaxed)
           << ",\"directQuarantined\":"
           << (transport_direct_quarantined_.load(std::memory_order_relaxed) ? 1 : 0)
           << ",\"dmaSyncStartNs\":" << timing_json(transport_dma_sync_start_)
           << ",\"mappingNs\":" << timing_json(transport_mapping_)
           << ",\"cpuPrepNs\":" << timing_json(transport_cpu_prep_)
           << ",\"consumeNs\":" << timing_json(transport_consume_)
           << ",\"cpuFiniNs\":" << timing_json(transport_cpu_fini_)
           << ",\"dmaSyncEndNs\":" << timing_json(transport_dma_sync_end_)
           << ",\"acknowledgementNs\":" << timing_json(transport_acknowledgement_)
           << ",\"packetToAckNs\":" << timing_json(transport_packet_to_ack_)
           << ",\"postAckNs\":" << timing_json(transport_post_ack_)
           << "},\"ink\":{\"batches\":" << ink_batches_.load(std::memory_order_relaxed)
           << ",\"segments\":" << ink_segments_.load(std::memory_order_relaxed)
           << ",\"immediateFirstSegments\":" << ink_immediate_.load(std::memory_order_relaxed)
           << ",\"batchWaitNs\":" << timing_json(ink_batch_wait_)
           << ",\"backendNs\":" << timing_json(ink_backend_)
           << ",\"dispatchAgeNs\":" << timing_json(ink_dispatch_age_)
           << ",\"inputGapNs\":" << timing_json(ink_input_gap_)
           << ",\"inputDeliveryNs\":" << timing_json(ink_input_delivery_)
           << ",\"strokes\":" << ink_strokes_.load(std::memory_order_relaxed)
           << ",\"strokeSegments\":"
           << ink_stroke_segments_.load(std::memory_order_relaxed)
           << ",\"strokeMaximumGapNs\":" << timing_json(ink_stroke_max_gap_)
           << ",\"strokeDurationNs\":" << timing_json(ink_stroke_duration_)
           << ",\"appCommits\":" << ink_app_commits_.load(std::memory_order_relaxed)
           << ",\"appCommittedSamples\":"
           << ink_app_committed_samples_.load(std::memory_order_relaxed)
           << ",\"appDrawNs\":" << timing_json(ink_app_draw_)
           << ",\"appCommitTransportNs\":" << timing_json(ink_commit_transport_)
           << ",\"frameGate\":{\"heldWhileActive\":"
           << ink_frames_held_active_.load(std::memory_order_relaxed)
           << ",\"heldWaitingCommit\":"
           << ink_frames_waiting_commit_.load(std::memory_order_relaxed)
           << ",\"explicitReleases\":"
           << ink_explicit_releases_.load(std::memory_order_relaxed)
           << ",\"automaticMatches\":"
           << ink_automatic_matches_.load(std::memory_order_relaxed)
           << ",\"fallbackWaitsArmed\":"
           << ink_fallback_releases_.load(std::memory_order_relaxed) << "}"
           << "},\"refreshes\":{\"automaticFull\":"
           << automatic_full_refreshes_.load(std::memory_order_relaxed)
           << ",\"otherFull\":" << other_full_refreshes_.load(std::memory_order_relaxed)
           << ",\"deferredForInk\":"
           << refreshes_deferred_for_ink_.load(std::memory_order_relaxed)
           << "},\"motion\":{\"active\":"
           << motion_active_.load(std::memory_order_relaxed)
           << ",\"entries\":" << motion_entries_.load(std::memory_order_relaxed)
           << ",\"fastFrames\":"
           << motion_fast_frames_.load(std::memory_order_relaxed)
           << ",\"skipped\":" << motion_skipped_.load(std::memory_order_relaxed)
           << ",\"exits\":" << motion_exits_.load(std::memory_order_relaxed)
           << ",\"repaintRequests\":"
           << motion_repaint_requests_.load(std::memory_order_relaxed)
           << ",\"touchEntries\":"
           << motion_touch_entries_.load(std::memory_order_relaxed)
           << ",\"absorbedRepairs\":"
           << motion_absorbed_repairs_.load(std::memory_order_relaxed)
           << ",\"qualitySettles\":"
           << motion_quality_settles_.load(std::memory_order_relaxed)
           << ",\"boundedSettles\":"
           << motion_bounded_settles_.load(std::memory_order_relaxed)
           << ",\"ghostDebtFlashes\":"
           << motion_ghost_debt_flashes_.load(std::memory_order_relaxed)
           << ",\"ghostDebtThresholdPixels\":"
           << motion_ghost_debt_threshold_pixels_.load(std::memory_order_relaxed)
           << ",\"lastGhostDebtPixels\":"
           << motion_last_ghost_debt_pixels_.load(std::memory_order_relaxed)
           << ",\"exactRepairs\":" << exact_repairs_.load(std::memory_order_relaxed)
           << ",\"exactRepairsDeferredForMotion\":"
           << exact_repairs_deferred_for_motion_.load(std::memory_order_relaxed)
           << ",\"motionFramesUsingAcceptDamage\":"
           << motion_frames_using_accept_damage_.load(std::memory_order_relaxed)
           << ",\"auditFrames\":" << audit_frames_.load(std::memory_order_relaxed)
           << ",\"auditFramesWithCorrections\":"
           << audit_frames_with_corrections_.load(std::memory_order_relaxed)
           << ",\"auditCorrectedTiles\":"
           << audit_corrected_tiles_.load(std::memory_order_relaxed)
           << ",\"auditCorrectedPixels\":"
           << audit_corrected_pixels_.load(std::memory_order_relaxed)
           << ",\"refreshCauses\":{\"unclassified\":"
           << full_refresh_causes_[0].load(std::memory_order_relaxed)
           << ",\"pixelDebt\":"
           << full_refresh_causes_[1].load(std::memory_order_relaxed)
           << ",\"presentCount\":"
           << full_refresh_causes_[2].load(std::memory_order_relaxed)
           << ",\"motionDebt\":"
           << full_refresh_causes_[3].load(std::memory_order_relaxed)
           << ",\"manual\":"
           << full_refresh_causes_[4].load(std::memory_order_relaxed)
           << ",\"resume\":"
           << full_refresh_causes_[5].load(std::memory_order_relaxed)
           << ",\"modeChange\":"
           << full_refresh_causes_[6].load(std::memory_order_relaxed)
           << ",\"activityDebt\":"
           << full_refresh_causes_[7].load(std::memory_order_relaxed)
           << ",\"readerDebt\":"
           << full_refresh_causes_[8].load(std::memory_order_relaxed)
           << ",\"tapCount\":"
           << full_refresh_causes_[9].load(std::memory_order_relaxed)
           << "}"
           << ",\"cleanupMethods\":{\"requested\":{\"none\":"
           << requested_cleanup_methods_[0].load(std::memory_order_relaxed)
           << ",\"colorFull\":"
           << requested_cleanup_methods_[1].load(std::memory_order_relaxed)
           << ",\"ghostBleachNow\":"
           << requested_cleanup_methods_[2].load(std::memory_order_relaxed)
           << ",\"ghostBleachThenColorFull\":"
           << requested_cleanup_methods_[3].load(std::memory_order_relaxed)
           << "},\"applied\":{\"none\":"
           << applied_cleanup_methods_[0].load(std::memory_order_relaxed)
           << ",\"colorFull\":"
           << applied_cleanup_methods_[1].load(std::memory_order_relaxed)
           << ",\"ghostBleachNow\":"
           << applied_cleanup_methods_[2].load(std::memory_order_relaxed)
           << ",\"ghostBleachThenColorFull\":"
           << applied_cleanup_methods_[3].load(std::memory_order_relaxed)
           << "},\"fallbacks\":"
           << cleanup_fallbacks_.load(std::memory_order_relaxed) << "}"
           << ",\"panelRegions\":{\"contentPixels\":"
           << panel_content_pixels_.load(std::memory_order_relaxed)
           << ",\"stripPixels\":"
           << panel_strip_pixels_.load(std::memory_order_relaxed)
           << ",\"readerCandidateCompletions\":"
           << reader_candidate_completions_.load(std::memory_order_relaxed) << "}"
           << ",\"readerRefresh\":{\"enabled\":"
           << reader_enabled_.load(std::memory_order_relaxed)
           << ",\"refreshPages\":"
           << reader_refresh_pages_.load(std::memory_order_relaxed)
           << ",\"pagesSinceClean\":"
           << reader_pages_since_clean_.load(std::memory_order_relaxed)
           << ",\"candidatePresents\":"
           << reader_candidate_presents_.load(std::memory_order_relaxed)
           << ",\"pending\":"
           << reader_pending_.load(std::memory_order_relaxed) << "}"
           << ",\"preRefreshRepairs\":"
           << pre_refresh_repairs_.load(std::memory_order_relaxed)
           << ",\"preRefreshRepairedPixels\":"
           << pre_refresh_repaired_pixels_.load(std::memory_order_relaxed)
           << ",\"dragToAdmissionNs\":" << timing_json(motion_drag_to_admission_)
           << ",\"admissionLockWaitNs\":" << timing_json(admission_lock_wait_)
           << "},\"displayBackend\":{\"updates\":"
           << backend_updates_.load(std::memory_order_relaxed)
           << ",\"inputRects\":" << backend_input_rects_.load(std::memory_order_relaxed)
           << ",\"submittedRects\":"
           << backend_submitted_rects_.load(std::memory_order_relaxed)
           << ",\"copiedPixels\":" << backend_copied_pixels_.load(std::memory_order_relaxed)
           << ",\"copyNs\":" << backend_copy_ns_.load(std::memory_order_relaxed)
           << ",\"submitNs\":" << backend_submit_ns_.load(std::memory_order_relaxed)
           << "},\"panelQueue\":{\"executing\":"
           << panel_executing_.load(std::memory_order_relaxed)
           << ",\"pending\":" << panel_pending_.load(std::memory_order_relaxed)
           << ",\"failed\":" << panel_failed_.load(std::memory_order_relaxed)
           << ",\"enqueued\":" << panel_enqueued_.load(std::memory_order_relaxed)
           << ",\"replaced\":" << panel_replaced_.load(std::memory_order_relaxed)
           << ",\"completed\":" << panel_completed_.load(std::memory_order_relaxed)
           << ",\"canceled\":" << panel_canceled_.load(std::memory_order_relaxed)
           << ",\"executingSequence\":"
           << panel_executing_sequence_.load(std::memory_order_relaxed)
           << ",\"pendingSequence\":"
           << panel_pending_sequence_.load(std::memory_order_relaxed)
           << ",\"completedSequence\":"
           << panel_completed_sequence_.load(std::memory_order_relaxed)
           << ",\"lastWaitNs\":"
           << panel_last_wait_ns_.load(std::memory_order_relaxed)
           << ",\"maximumWaitNs\":"
           << panel_maximum_wait_ns_.load(std::memory_order_relaxed)
           << ",\"lastExecutionNs\":"
           << panel_last_execution_ns_.load(std::memory_order_relaxed)
           << ",\"maximumExecutionNs\":"
           << panel_maximum_execution_ns_.load(std::memory_order_relaxed)
           << ",\"interactionGeneration\":"
           << panel_interaction_generation_.load(std::memory_order_relaxed)
           << ",\"interactionActive\":"
           << panel_interaction_active_.load(std::memory_order_relaxed)
           << ",\"executingTerminal\":"
           << panel_executing_terminal_.load(std::memory_order_relaxed)
           << ",\"pendingTerminal\":"
           << panel_pending_terminal_.load(std::memory_order_relaxed)
           << "}}\n";
    return output.str();
}

bool PerformanceMetrics::write_json(const std::string& path, std::string& error) const {
    const std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::out | std::ios::trunc);
        output << to_json();
        if (!output) {
            error = "cannot write display metrics: " + std::string(std::strerror(errno));
            return false;
        }
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        error = "cannot publish display metrics: " + std::string(std::strerror(errno));
        static_cast<void>(::unlink(temporary.c_str()));
        return false;
    }
    return true;
}

} // namespace rm::android
