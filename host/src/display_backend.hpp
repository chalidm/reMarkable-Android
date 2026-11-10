// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/color_adjustment.hpp"
#include "rm_android/display_policy.hpp"
#include "rm_android/frame_protocol.hpp"
#include "rm_android/ink_protocol.hpp"
#include "rm_android/performance_metrics.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace rm::android {

struct PanelQueueSnapshot {
    bool executing{};
    bool pending{};
    bool failed{};
    std::uint64_t enqueued{};
    std::uint64_t replaced{};
    std::uint64_t completed{};
    std::uint64_t canceled{};
    std::uint64_t executing_sequence{};
    std::uint64_t pending_sequence{};
    std::uint64_t completed_sequence{};
    std::uint64_t last_wait_ns{};
    std::uint64_t maximum_wait_ns{};
    std::uint64_t last_execution_ns{};
    std::uint64_t maximum_execution_ns{};
    std::uint64_t interaction_generation{};
    bool interaction_active{};
    bool executing_terminal{};
    bool pending_terminal{};
    // A color_full request remains owed until the owner thread successfully
    // submits the newest complete frame with that waveform. Cancellation and
    // latest-slot replacement must not silently erase this bit.
    bool full_refresh_owed{};
    // Exact visible area of successfully submitted mono-fast latest-frame
    // jobs. Displayd snapshots this at motion boundaries, so frames replaced
    // before reaching Quill do not manufacture ghost debt.
    std::uint64_t mono_fast_pixels{};
    // Complete-scene identity carried by Color #6. Candidate generation says
    // which canonical revision a slot owns; identity recognizes a later
    // return to pixels already on glass.
    std::uint64_t executing_scene_generation{};
    std::uint64_t pending_scene_generation{};
    std::uint64_t completed_scene_generation{};
    std::uint64_t executing_scene_identity{};
    std::uint64_t pending_scene_identity{};
    std::uint64_t completed_scene_identity{};
    UpdateMode executing_mode{UpdateMode::mono_fast};
    UpdateMode pending_mode{UpdateMode::mono_fast};
    FullRefreshCause executing_full_refresh_cause{FullRefreshCause::none};
    FullRefreshCause pending_full_refresh_cause{FullRefreshCause::none};
    FullRefreshCause owed_full_refresh_cause{FullRefreshCause::none};
};

// Facts about a queued job that must survive replacement and be readable at
// completion. Defaulted so paths with nothing to declare stay unchanged, and
// the default is the conservative one: damage counts as page content.
struct PanelJobContext {
    bool status_bar_only{};
    // The selected per-app mode is monochrome. This is deliberately separate
    // from UpdateMode: a manual/resume/mode-transition cleanup still uses the
    // panel's color_full pigment cycle, but the pixels copied for that cycle
    // must remain luminance-only.
    bool monochrome_output{};
    FullRefreshCause full_refresh_cause{FullRefreshCause::none};
    PanelCleanupMethod cleanup_method{PanelCleanupMethod::none};
    // Exact application-band geometry selected by displayd. Zero/zero or a
    // false enable bit retains the legacy one-waveform job.
    std::int32_t content_top{};
    std::int32_t content_bottom{};
    bool per_region_waveforms{};
    // Large, stable content snapshot eligible for the reader page ledger.
    // Queue replacement preserves this bit onto the newest canonical frame.
    bool reader_page_candidate{};
    // Physical touch epoch captured when the frame was admitted. This is
    // deliberately separate from the drag epoch used for stale-frame
    // cancellation: page taps and page swipes must both de-duplicate a burst
    // of renderer frames into one page transition.
    std::uint64_t reader_interaction_generation{};
    // Zero outside Color #6. These identify the complete RGB scene carried by
    // this job independently of guest sequence numbers and queue replacement.
    std::uint64_t scene_generation{};
    std::uint64_t scene_identity{};
    // Final cancellable owner-queue window for a replaceable frame. Color #6
    // uses this only for ordinary, cause-less full scenes so a foreground
    // transition published a few milliseconds later can downgrade the scene
    // before Quill begins. Semantic terminal jobs leave it zero.
    std::uint64_t replaceable_guard_ns{};
};

struct PanelCompletion {
    std::uint64_t sequence{};
    // Host steady-clock timestamp captured when this immutable snapshot
    // entered the owner queue. Guest sequence numbers restart on reconnect,
    // so displayd uses this to order completions around foreground app edges.
    std::uint64_t enqueued_ns{};
    UpdateMode mode{UpdateMode::mono_fast};
    std::uint64_t changed_pixels{};
    std::uint64_t completed_ns{};
    bool automatic_full_refresh{};
    // Classified by displayd from the producer's own damage, before tile
    // rounding could widen it into the application's top rows.
    bool status_bar_only{};
    bool monochrome_output{};
    FullRefreshCause full_refresh_cause{FullRefreshCause::none};
    PanelCleanupMethod requested_cleanup_method{PanelCleanupMethod::none};
    PanelCleanupMethod applied_cleanup_method{PanelCleanupMethod::none};
    std::uint64_t content_pixels{};
    std::uint64_t strip_pixels{};
    bool reader_page_candidate{};
    std::uint64_t reader_interaction_generation{};
    // Cumulative mono-fast area at this exact owner-thread completion. A
    // later fast job may already have completed by the time displayd drains
    // the queue, so the current queue snapshot cannot safely pay debt for a
    // preceding full refresh.
    std::uint64_t mono_fast_pixels{};
    std::uint64_t scene_generation{};
    std::uint64_t scene_identity{};
    // Exact normalized damage which successfully reached Quill. displayd
    // uses it to distinguish page-content debt from status-bar-only churn at
    // completion time, preserving owner order across mailbox replacement.
    std::vector<Rect> damage;
};

struct StartupPanelResult {
    bool success{};
    std::uint64_t completed_ns{};
    std::string error;
};

class DisplayBackend {
public:
    virtual ~DisplayBackend() = default;
    virtual bool initialize(std::string& error) = 0;
    virtual bool update(std::span<const std::byte> frame, std::span<const Rect> damage,
                        PixelFormat format, UpdateMode mode, std::uint64_t sequence,
                        std::string& error,
                        const ColorAdjustment& adjustment = ColorAdjustment{},
                        const PanelJobContext& context = PanelJobContext{},
                        PanelCleanupMethod* applied_cleanup_method = nullptr) = 0;
    virtual bool refresh(std::span<const Rect> damage, UpdateMode mode,
                         std::uint64_t sequence, std::string& error) = 0;
    // Blend one tightly packed RGBA overlay over the last frame that was
    // successfully submitted to the physical panel, then present the result
    // with a complete colour refresh. This deliberately does not use the
    // Android canonical frame: during screen-off SurfaceFlinger may already
    // have replaced that frame with black even though the e-ink glass still
    // holds the preceding page.
    virtual bool present_standby_overlay(
        std::span<const std::byte> rgba_overlay,
        std::uint64_t sequence, std::string& error) = 0;
    // Freeze/unfreeze the target-specific panel-authoritative standby shadow.
    // The thread-owned wrapper treats freeze as a barrier: an update already
    // running finishes first, queued work cannot overtake it, and the concrete
    // backend snapshots the complete buffer that matches the last panel
    // submission. Targets which do not need a shadow keep the default no-op
    // and therefore preserve their established path exactly.
    virtual void set_standby_base_frozen(bool) {}
    virtual bool ink(std::span<const InkEventWire> segments, std::string& error,
                     const ColorAdjustment& adjustment = ColorAdjustment{},
                     bool monochrome_output = false) = 0;
    // Draw or erase the immediate capacitive-finger indicator. `background`
    // contains tightly packed canonical pixels for `damage`; the backend
    // applies the current colour transform, optionally adds the dual-tone
    // ring, and submits only that region through mono_fast. This operation is
    // separate from predictive pen ink and never changes DisplayPolicy state.
    virtual bool finger_feedback(std::span<const std::byte> background,
                                 Rect damage, PixelFormat format,
                                 std::int32_t center_x, std::int32_t center_y,
                                 bool visible, std::string& error,
                                 const ColorAdjustment& adjustment =
                                     ColorAdjustment{},
                                 bool monochrome_output = false) = 0;
    // Publish the selected output contract without waiting behind an active
    // waveform. The owner applies it to pending/owed jobs at execution time,
    // closing the race where a colour cleanup queued just before a mode switch
    // could run after the switch and briefly put colour back on glass.
    virtual void set_monochrome_output(bool) {}
    // Keep ingesting Android frames while deliberately withholding panel
    // writes. First boot uses this after painting one stable loading frame:
    // displayd's canonical scene can converge in the background, then one
    // exact color_full submission replaces the loading frame atomically.
    virtual void set_output_suppressed(bool) {}
    // Replace the loading image with an immutable full scene on the panel
    // owner, without blocking frame admission. Only one release may be in
    // flight. Ordinary frames can queue behind it; the future becomes ready
    // only after the physical clean succeeds or fails, never at admission.
    // The caller keeps the startup input gate held until successful completion.
    virtual std::future<StartupPanelResult> release_startup_frame(
        std::span<const std::byte>, PixelFormat, std::uint64_t,
        const ColorAdjustment&, const PanelJobContext&) {
        std::promise<StartupPanelResult> completion;
        auto result = completion.get_future();
        completion.set_value({false, 0, "backend has no startup release queue"});
        return result;
    }
    // Queue a host-owned complete frame for the panel owner thread. There is
    // exactly one executing slot and one replaceable pending slot; replacing
    // the latter carries its damage into the newest complete frame. The call
    // copies the cacheable canonical frame before returning and never waits
    // for Quill or a waveform submission.
    virtual bool enqueue_latest(std::span<const std::byte> frame,
                                std::span<const Rect> damage,
                                PixelFormat format, UpdateMode mode,
                                std::uint64_t sequence,
                                std::span<const InkEventWire> overlay,
                                bool terminal,
                                bool automatic_full_refresh,
                                std::uint64_t interaction_generation,
                                std::string& error,
                                bool* queued = nullptr,
                                const ColorAdjustment& adjustment = ColorAdjustment{},
                                const PanelJobContext& context = PanelJobContext{}) = 0;
    // Publish drag intent before the next Android frame arrives. This is the
    // cancellation boundary for pending panel work: the owner carries its
    // damage into the next canonical frame, so touch never waits for Quill and
    // cancellation cannot leave stale glass behind.
    virtual void begin_interaction(std::uint64_t generation) = 0;
    virtual void end_interaction(std::uint64_t generation) = 0;
    // Cancel only a job which has not begun. The executing panel operation is
    // deliberately non-preemptible because Quill has no cancellation ABI.
    // Returned damage includes work already canceled by begin_interaction();
    // it must ride on the next complete frame and its terminal quality union.
    virtual std::vector<Rect> cancel_pending_latest() = 0;
    // Revoke only an unstarted full-panel job with the specified semantic
    // cause. Unlike interaction cancellation, lifecycle supersession really
    // does forgive that obsolete intent: a later exact app endpoint will earn
    // a new one from its own pixels.
    virtual std::vector<Rect> cancel_pending_refresh(FullRefreshCause cause) = 0;
    [[nodiscard]] virtual PanelQueueSnapshot panel_queue() const = 0;
    // Drain successful latest-frame submissions in owner order. DisplayPolicy
    // and metrics consume these rather than treating queue admission as proof
    // that a waveform reached Quill.
    virtual std::vector<PanelCompletion> take_panel_completions() = 0;
    // Asynchronous failures are sticky. The first caller receives the text;
    // subsequent queue attempts continue to fail until displayd restarts.
    virtual bool take_async_error(std::string& error) = 0;
    [[nodiscard]] virtual BackendMetricSnapshot stats() = 0;
    virtual void pump() {}
};

std::unique_ptr<DisplayBackend> make_simulator_backend(const std::string& output_directory,
                                                       bool write_frames,
                                                       bool retain_standby_base =
                                                           kRequiresFrozenStandbyBase);
std::unique_ptr<DisplayBackend> make_quill_backend(
    const std::string& library_path,
    std::chrono::milliseconds color_full_settle = std::chrono::milliseconds{0});
// Exposed for deterministic queue tests and for backends added later; runtime
// factories below always return this ownership wrapper.
std::unique_ptr<DisplayBackend> make_thread_owned_backend(
    std::unique_ptr<DisplayBackend> backend,
    std::chrono::milliseconds color_full_settle = std::chrono::milliseconds{0},
    bool compact_latest_slots = false);

} // namespace rm::android
