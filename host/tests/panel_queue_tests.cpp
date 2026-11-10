// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "../src/display_backend.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace rm::android;

class BlockingBackend final : public DisplayBackend {
public:
    bool initialize(std::string&) override { return true; }

    bool update(std::span<const std::byte> frame, std::span<const Rect> damage,
                PixelFormat format, UpdateMode mode, std::uint64_t sequence,
                std::string& error, const ColorAdjustment& adjustment,
                const PanelJobContext& context,
                PanelCleanupMethod* applied_cleanup_method) override {
        std::unique_lock lock(mutex_);
        entered_ = true;
        changed_.notify_all();
        changed_.wait(lock, [&] { return !blocked_; });
        last_sequence_ = sequence;
        last_mode_ = mode;
        last_format_ = format;
        last_frame_size_ = frame.size();
        last_byte_ = frame.empty() ? std::byte{} : frame.front();
        last_second_byte_ = frame.size() > 1 ? frame[1] : std::byte{};
        last_damage_.assign(damage.begin(), damage.end());
        last_adjustment_ = adjustment;
        last_monochrome_output_ = context.monochrome_output;
        ++updates_;
        if (applied_cleanup_method != nullptr) {
            *applied_cleanup_method = mode == UpdateMode::color_full
                ? PanelCleanupMethod::color_full
                : PanelCleanupMethod::none;
        }
        if (fail_) {
            error = "injected panel failure";
            return false;
        }
        return true;
    }

    bool refresh(std::span<const Rect>, UpdateMode, std::uint64_t,
                 std::string&) override { return true; }
    bool present_standby_overlay(std::span<const std::byte>, std::uint64_t,
                                 std::string&) override {
        std::lock_guard lock(mutex_);
        standby_overlay_presented_ = true;
        changed_.notify_all();
        return true;
    }
    bool ink(std::span<const InkEventWire>, std::string&,
             const ColorAdjustment&, bool) override { return true; }
    bool finger_feedback(std::span<const std::byte>, Rect, PixelFormat,
                         std::int32_t, std::int32_t, bool, std::string&,
                         const ColorAdjustment&, bool) override { return true; }
    void set_standby_base_frozen(bool frozen) override {
        standby_base_frozen_.store(frozen);
        standby_freeze_calls_.fetch_add(1);
    }
    bool enqueue_latest(std::span<const std::byte> frame,
                        std::span<const Rect> damage, PixelFormat format,
                        UpdateMode mode, std::uint64_t sequence,
                        std::span<const InkEventWire>, bool, bool, std::uint64_t,
                        std::string& error, bool* queued,
                        const ColorAdjustment& adjustment,
                        const PanelJobContext& /*context*/) override {
        if (queued != nullptr) *queued = false;
        if (!update(frame, damage, format, mode, sequence, error, adjustment,
                    PanelJobContext{}, nullptr)) return false;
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
    BackendMetricSnapshot stats() override { return {}; }

    bool wait_entered(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return entered_; });
    }
    void release() {
        std::lock_guard lock(mutex_);
        blocked_ = false;
        changed_.notify_all();
    }
    void block() {
        std::lock_guard lock(mutex_);
        blocked_ = true;
        entered_ = false;
    }
    void fail_next() {
        std::lock_guard lock(mutex_);
        fail_ = true;
    }
    std::uint64_t last_sequence() const {
        std::lock_guard lock(mutex_);
        return last_sequence_;
    }
    std::byte last_byte() const {
        std::lock_guard lock(mutex_);
        return last_byte_;
    }
    std::byte last_second_byte() const {
        std::lock_guard lock(mutex_);
        return last_second_byte_;
    }
    PixelFormat last_format() const {
        std::lock_guard lock(mutex_);
        return last_format_;
    }
    std::size_t last_frame_size() const {
        std::lock_guard lock(mutex_);
        return last_frame_size_;
    }
    UpdateMode last_mode() const {
        std::lock_guard lock(mutex_);
        return last_mode_;
    }
    bool last_monochrome_output() const {
        std::lock_guard lock(mutex_);
        return last_monochrome_output_;
    }
    std::vector<Rect> last_damage() const {
        std::lock_guard lock(mutex_);
        return last_damage_;
    }
    ColorAdjustment last_adjustment() const {
        std::lock_guard lock(mutex_);
        return last_adjustment_;
    }
    bool standby_overlay_presented() const {
        std::lock_guard lock(mutex_);
        return standby_overlay_presented_;
    }
    bool standby_base_frozen() const { return standby_base_frozen_.load(); }
    std::uint64_t standby_freeze_calls() const {
        return standby_freeze_calls_.load();
    }
private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool blocked_{true};
    bool entered_{};
    bool fail_{};
    std::uint64_t updates_{};
    std::uint64_t last_sequence_{};
    UpdateMode last_mode_{UpdateMode::mono_fast};
    PixelFormat last_format_{PixelFormat::xrgb8888};
    std::size_t last_frame_size_{};
    std::byte last_byte_{};
    std::byte last_second_byte_{};
    std::vector<Rect> last_damage_;
    ColorAdjustment last_adjustment_{};
    bool last_monochrome_output_{};
    bool standby_overlay_presented_{};
    std::atomic<bool> standby_base_frozen_{};
    std::atomic<std::uint64_t> standby_freeze_calls_{};
};

bool wait_for_queue(const DisplayBackend& backend,
                    const std::function<bool(const PanelQueueSnapshot&)>& predicate,
                    std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate(backend.panel_queue())) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate(backend.panel_queue());
}

} // namespace

int main() {
    using namespace rm::android;
    auto implementation = std::make_unique<BlockingBackend>();
    auto* observed = implementation.get();
    auto backend = make_thread_owned_backend(std::move(implementation));
    std::string error;
    if (!backend->initialize(error)) {
        std::cerr << error << '\n';
        return 1;
    }

    const auto bytes = static_cast<std::size_t>(kDisplayStride) * kDisplayHeight;
    std::vector<std::byte> first(bytes, std::byte{1});
    std::vector<std::byte> second(bytes, std::byte{2});
    std::vector<std::byte> third(bytes, std::byte{3});
    const std::vector<Rect> first_damage{{0, 0, 32, 32}};
    const std::vector<Rect> second_damage{{100, 100, 32, 32}};
    const std::vector<Rect> third_damage{{300, 300, 32, 32}};
    ColorAdjustment newest_adjustment;
    newest_adjustment.saturation = 140;
    newest_adjustment.temperature = 20;
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 1, {}, false, false, 0, error) ||
        !observed->wait_entered(std::chrono::seconds(1))) {
        std::cerr << "cannot establish bounded queue: " << error << '\n';
        return 1;
    }
    const auto enqueue_begin = std::chrono::steady_clock::now();
    if (!backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 2, {}, false, false, 0, error) ||
        !backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 3, {}, false, false, 0, error,
                                 nullptr, newest_adjustment)) {
        std::cerr << "cannot establish bounded queue: " << error << '\n';
        return 1;
    }
    if (std::chrono::steady_clock::now() - enqueue_begin >=
        std::chrono::milliseconds(250)) {
        std::cerr << "latest enqueue waited behind the blocked panel owner\n";
        return 1;
    }
    auto snapshot = backend->panel_queue();
    if (!snapshot.executing || !snapshot.pending || snapshot.enqueued != 3 ||
        snapshot.replaced != 1 || snapshot.executing_sequence != 1 ||
        snapshot.pending_sequence != 3) {
        std::cerr << "latest queue exceeded or failed to replace its pending slot\n";
        return 1;
    }

    observed->release();
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 2;
        }, std::chrono::seconds(1))) {
        std::cerr << "latest queue did not drain\n";
        return 1;
    }
    const auto final_damage = observed->last_damage();
    snapshot = backend->panel_queue();
    if (observed->last_sequence() != 3 || observed->last_byte() != std::byte{3} ||
        snapshot.completed_sequence != 3 || snapshot.maximum_execution_ns == 0 ||
        snapshot.mono_fast_pixels != 3U * 32U * 32U ||
        observed->last_adjustment() != newest_adjustment ||
        final_damage != normalize_damage(
            std::vector<Rect>{{100, 100, 32, 32}, {300, 300, 32, 32}})) {
        std::cerr << "replacement did not preserve pixels, damage, or actual fast debt\n";
        return 1;
    }

    // A drag is published from the input thread, before another Android frame
    // exists. It must cancel a pending terminal/cosmetic job without waiting
    // for the already executing Quill call, and its damage must ride on the
    // first frame of the new interaction.
    observed->block();
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 10, {}, false, false, 0, error) ||
        !observed->wait_entered(std::chrono::seconds(1)) ||
        !backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 11, {}, true, false, 0, error)) {
        std::cerr << "cannot establish cancellable repair queue: " << error << '\n';
        return 1;
    }
    backend->begin_interaction(1);
    if (!backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 12, {}, false, false, 1, error)) {
        std::cerr << "cannot enqueue replacement interaction frame: " << error << '\n';
        return 1;
    }
    observed->release();
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 4;
        }, std::chrono::seconds(1))) {
        std::cerr << "interaction cancellation queue did not drain\n";
        return 1;
    }
    if (observed->last_sequence() != 12 ||
        observed->last_mode() != UpdateMode::mono_fast ||
        observed->last_damage() != normalize_damage(
            std::vector<Rect>{{100, 100, 32, 32}, {300, 300, 32, 32}})) {
        std::cerr << "drag did not cancel repair or preserve its damage\n";
        return 1;
    }
    backend->end_interaction(1);

    // A pre-drag frame can finish its guest-side consume after the drag has
    // already ended. Its captured generation is still old, so it must be
    // rejected by the mailbox (not merely while interaction_active is true),
    // and its damage must ride on the next current-generation frame.
    bool stale_queued = true;
    if (!backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 13, {}, false, false, 0, error,
                                 &stale_queued) || stale_queued) {
        std::cerr << "late pre-drag frame escaped generation rejection\n";
        return 1;
    }
    bool current_queued = false;
    if (!backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 14, {}, false, false, 1, error,
                                 &current_queued) || !current_queued ||
        !wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 14;
        }, std::chrono::seconds(1))) {
        std::cerr << "current frame did not absorb stale-generation damage\n";
        return 1;
    }
    if (observed->last_damage() != normalize_damage(
            std::vector<Rect>{{100, 100, 32, 32}, {300, 300, 32, 32}})) {
        std::cerr << "stale-generation damage was not preserved\n";
        return 1;
    }

    // The opposite side of the ordering race is equally important: a frame
    // which already carries the newly published generation may queue before
    // begin_interaction() acquires the mailbox lock. The begin call must keep
    // that current interactive frame while still canceling old/terminal work.
    observed->block();
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 15, {}, false, false, 1, error) ||
        !observed->wait_entered(std::chrono::seconds(1))) {
        std::cerr << "cannot establish generation-order race\n";
        return 1;
    }
    bool future_queued = false;
    if (!backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 16, {}, false, false, 2, error,
                                 &future_queued) || !future_queued) {
        std::cerr << "cannot enqueue current-generation interaction frame\n";
        return 1;
    }
    backend->begin_interaction(2);
    const auto during_begin = backend->panel_queue();
    if (!during_begin.pending || during_begin.pending_sequence != 16) {
        std::cerr << "begin_interaction canceled its own generation\n";
        return 1;
    }
    observed->release();
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 16;
        }, std::chrono::seconds(1))) {
        std::cerr << "current-generation interaction frame did not execute\n";
        return 1;
    }
    backend->end_interaction(2);

    // With no active panel call, a terminal job would normally become active
    // as soon as its short commit guard expires. A new interaction arriving
    // inside that guard must cancel it deterministically, not merely make the
    // test pass because some unrelated operation happened to keep Quill busy.
    if (!backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 20, {}, true, false, 2, error)) {
        std::cerr << "cannot enqueue guarded terminal repair: " << error << '\n';
        return 1;
    }
    backend->begin_interaction(3);
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.canceled >= 3;
        }, std::chrono::seconds(1))) {
        std::cerr << "interaction did not cancel a guarded terminal repair\n";
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(75));
    if (observed->last_sequence() != 16) {
        std::cerr << "canceled terminal repair reached the panel owner\n";
        return 1;
    }
    if (backend->cancel_pending_latest() != normalize_damage(second_damage)) {
        std::cerr << "interaction-canceled terminal damage was not recoverable\n";
        return 1;
    }
    backend->end_interaction(3);

    // A replaceable full-refresh frame carries an obligation, not just a mode
    // bit. Replacing it with a newer complete frame must submit that newest
    // content through color_full, copy the whole canonical frame for Quill's
    // whole-panel waveform, and report completion only after update returns.
    observed->block();
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 30, {}, false, false, 3, error) ||
        !observed->wait_entered(std::chrono::seconds(1)) ||
        !backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color_full, 31, {}, false, true, 3, error) ||
        !backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 32, {}, false, false, 3, error)) {
        std::cerr << "cannot establish replaceable full-refresh queue: " << error << '\n';
        return 1;
    }
    if (!backend->panel_queue().full_refresh_owed) {
        std::cerr << "full-refresh intent was not retained while pending\n";
        return 1;
    }
    observed->release();
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 32;
        }, std::chrono::seconds(1))) {
        std::cerr << "replacement full-refresh queue did not drain\n";
        return 1;
    }
    const std::vector<Rect> whole_panel{{
        0, 0, static_cast<std::int32_t>(kDisplayWidth),
        static_cast<std::int32_t>(kDisplayHeight)}};
    if (observed->last_sequence() != 32 ||
        observed->last_mode() != UpdateMode::color_full ||
        observed->last_damage() != whole_panel ||
        backend->panel_queue().full_refresh_owed) {
        std::cerr << "replacement dropped full intent or used partial full-refresh pixels\n";
        return 1;
    }
    auto completions = backend->take_panel_completions();
    const auto replacement_completion = std::find_if(
        completions.begin(), completions.end(), [](const PanelCompletion& completion) {
            return completion.sequence == 32;
        });
    if (replacement_completion == completions.end() ||
        replacement_completion->mode != UpdateMode::color_full ||
        !replacement_completion->automatic_full_refresh) {
        std::cerr << "full-refresh completion accounting lost replacement intent\n";
        return 1;
    }

    // Touch may cancel a guarded full refresh, but it may not forgive the
    // physical debt. The next terminal quality frame is the first safe point
    // to promote that owed intent back to color_full.
    if (!backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color_full, 40, {}, true, true, 3, error)) {
        std::cerr << "cannot enqueue cancelable full-refresh intent\n";
        return 1;
    }
    backend->begin_interaction(4);
    backend->end_interaction(4);
    if (!backend->panel_queue().full_refresh_owed ||
        !backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 41, {}, true, false, 4, error) ||
        !wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 41;
        }, std::chrono::seconds(1)) ||
        observed->last_mode() != UpdateMode::color_full ||
        backend->panel_queue().full_refresh_owed) {
        std::cerr << "interaction cancellation forgave an owed full refresh\n";
        return 1;
    }

    // A foreground Activity edge can prove that an exact cleanup snapshot is
    // obsolete before it reaches Quill. Unlike touch cancellation, revoking
    // this specifically tagged job must also forgive its old full-refresh
    // intent so the next partial component frame is not promoted immediately.
    PanelJobContext activity_context;
    activity_context.full_refresh_cause = FullRefreshCause::activity_debt;
    observed->block();
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 50, {}, false, false, 4,
                                 error) ||
        !observed->wait_entered(std::chrono::seconds(1)) ||
        !backend->enqueue_latest(
            second, second_damage, PixelFormat::xrgb8888,
            UpdateMode::color_full, 51, {}, true, false, 4, error, nullptr,
            ColorAdjustment{}, activity_context)) {
        std::cerr << "cannot establish superseded activity refresh\n";
        return 1;
    }
    const auto revoked = backend->cancel_pending_refresh(
        FullRefreshCause::activity_debt);
    if (revoked != normalize_damage(second_damage) ||
        backend->panel_queue().pending ||
        backend->panel_queue().full_refresh_owed) {
        std::cerr << "component edge did not revoke only the old activity refresh\n";
        return 1;
    }
    if (!backend->enqueue_latest(third, third_damage, PixelFormat::xrgb8888,
                                 UpdateMode::color, 52, {}, false, false, 4,
                                 error)) {
        std::cerr << "cannot enqueue the continued component frame\n";
        return 1;
    }
    observed->release();
    if (!wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 52;
        }, std::chrono::seconds(1)) ||
        observed->last_mode() != UpdateMode::color) {
        std::cerr << "revoked activity intent leaked onto the continued frame\n";
        return 1;
    }

    // Color #6 holds only ordinary cause-less full scenes at the final owner
    // boundary. This closes the frame-admission -> TaskMovedToFront race while
    // leaving manual, mode, motion and activity terminal work non-preemptible.
    PanelJobContext transition_context;
    transition_context.scene_generation = 7;
    transition_context.scene_identity = 0x1234;
    transition_context.replaceable_guard_ns = 200'000'000ULL;
    if (!backend->enqueue_latest(
            second, second_damage, PixelFormat::xrgb8888,
            UpdateMode::color_full, 53, {}, false, false, 4, error, nullptr,
            ColorAdjustment{}, transition_context)) {
        std::cerr << "cannot enqueue guarded transition candidate\n";
        return 1;
    }
    const auto transition_canceled = backend->cancel_pending_refresh(
        FullRefreshCause::none);
    if (transition_canceled != normalize_damage(second_damage) ||
        backend->panel_queue().pending ||
        backend->panel_queue().full_refresh_owed) {
        std::cerr << "transition edge did not revoke guarded ordinary full scene\n";
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(225));
    if (backend->panel_queue().completed_sequence == 53) {
        std::cerr << "revoked transition candidate reached the panel owner\n";
        return 1;
    }

    PanelJobContext ghost_context;
    ghost_context.full_refresh_cause = FullRefreshCause::reader_debt;
    ghost_context.cleanup_method = PanelCleanupMethod::ghost_bleach_now;
    ghost_context.content_top = static_cast<std::int32_t>(kStatusBarHeight);
    ghost_context.content_bottom = static_cast<std::int32_t>(
        kDisplayHeight - kNavigationBarHeight);
    ghost_context.per_region_waveforms = true;
    if (!backend->enqueue_latest(
            third, whole_panel, PixelFormat::xrgb8888,
            UpdateMode::color_full, 60, {}, true, true, 4, error, nullptr,
            ColorAdjustment{}, ghost_context) ||
        !wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 60;
        }, std::chrono::seconds(1))) {
        std::cerr << "cannot complete GhostControl comparison job\n";
        return 1;
    }
    completions = backend->take_panel_completions();
    const auto ghost_completion = std::find_if(
        completions.begin(), completions.end(), [](const PanelCompletion& completion) {
            return completion.sequence == 60;
        });
    const auto expected_content_pixels =
        static_cast<std::uint64_t>(kDisplayWidth) *
        (kDisplayHeight - kStatusBarHeight - kNavigationBarHeight);
    if (ghost_completion == completions.end() ||
        ghost_completion->requested_cleanup_method !=
            PanelCleanupMethod::ghost_bleach_now ||
        ghost_completion->applied_cleanup_method !=
            PanelCleanupMethod::color_full ||
        ghost_completion->full_refresh_cause != FullRefreshCause::reader_debt ||
        ghost_completion->content_pixels != expected_content_pixels ||
        ghost_completion->strip_pixels !=
            static_cast<std::uint64_t>(kDisplayWidth) *
                (kStatusBarHeight + kNavigationBarHeight)) {
        std::cerr << "cleanup method fallback or system-band accounting was lost\n";
        return 1;
    }

    PanelJobContext combined_context = ghost_context;
    combined_context.full_refresh_cause = FullRefreshCause::mode_change;
    combined_context.cleanup_method =
        PanelCleanupMethod::ghost_bleach_then_color_full;
    if (!backend->enqueue_latest(
            third, whole_panel, PixelFormat::xrgb8888,
            UpdateMode::color_full, 61, {}, false, false, 4, error, nullptr,
            ColorAdjustment{}, combined_context) ||
        !wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending &&
                   state.completed_sequence == 61;
        }, std::chrono::seconds(1))) {
        std::cerr << "cannot complete combined full-frame cleanup job\n";
        return 1;
    }
    completions = backend->take_panel_completions();
    const auto combined_completion = std::find_if(
        completions.begin(), completions.end(), [](const PanelCompletion& completion) {
            return completion.sequence == 61;
        });
    if (combined_completion == completions.end() ||
        combined_completion->requested_cleanup_method !=
            PanelCleanupMethod::ghost_bleach_then_color_full ||
        combined_completion->applied_cleanup_method !=
            PanelCleanupMethod::color_full ||
        combined_completion->changed_pixels !=
            static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight) {
        std::cerr << "combined cleanup identity was not preserved by the panel queue\n";
        return 1;
    }

    observed->fail_next();
    if (!backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                 UpdateMode::mono_fast, 4, {}, false, false, 4, error) ||
        !wait_for_queue(*backend, [](const PanelQueueSnapshot& state) {
            return state.failed;
        }, std::chrono::seconds(1)) ||
        !backend->take_async_error(error) || error != "injected panel failure") {
        std::cerr << "asynchronous panel failure was not made sticky\n";
        return 1;
    }
    if (backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                UpdateMode::mono_fast, 5, {}, false, false, 0, error)) {
        std::cerr << "queue accepted work after an asynchronous panel failure\n";
        return 1;
    }

    // The Quill backend synchronizes the vendor queue before update returns.
    // The owner may retain a short post-sync handoff guard, during which a
    // following partial update remains pending while enqueue stays non-blocking.
    auto settle_implementation = std::make_unique<BlockingBackend>();
    auto* settle_observed = settle_implementation.get();
    constexpr auto full_settle = std::chrono::milliseconds(80);
    auto settle_backend = make_thread_owned_backend(
        std::move(settle_implementation), full_settle);
    if (!settle_backend->initialize(error) ||
        !settle_backend->enqueue_latest(first, first_damage, PixelFormat::xrgb8888,
                                        UpdateMode::color_full, 70, {}, false, false, 0,
                                        error) ||
        !settle_observed->wait_entered(std::chrono::seconds(1))) {
        std::cerr << "cannot establish full-refresh settle queue: " << error << '\n';
        return 1;
    }
    const auto full_returned_at = std::chrono::steady_clock::now();
    if (!settle_backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                        UpdateMode::color, 71, {}, false, false, 0,
                                        error)) {
        std::cerr << "follow-up enqueue blocked behind full refresh: " << error << '\n';
        return 1;
    }
    settle_observed->release();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto during_settle = settle_backend->panel_queue();
    if (!during_settle.executing || !during_settle.pending ||
        during_settle.completed != 0 || settle_observed->last_sequence() != 70) {
        std::cerr << "partial update escaped the full-refresh settle barrier\n";
        return 1;
    }
    if (!wait_for_queue(*settle_backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 2;
        }, std::chrono::seconds(1)) ||
        std::chrono::steady_clock::now() - full_returned_at <
            std::chrono::milliseconds(60) ||
        settle_observed->last_sequence() != 71) {
        std::cerr << "full-refresh settle barrier did not release the newest frame\n";
        return 1;
    }

    // Runtime factories enable compact slots: the immutable owner mailbox
    // stores RGB565 while the backend still receives the same scene and
    // waveform metadata. Tests opt in explicitly so all queue semantics above
    // continue to exercise their byte-for-byte legacy path too.
    auto compact_implementation = std::make_unique<BlockingBackend>();
    auto* compact_observed = compact_implementation.get();
    auto compact_backend = make_thread_owned_backend(
        std::move(compact_implementation), std::chrono::milliseconds{0}, true);
    auto compact_frame = first;
    compact_frame[0] = std::byte{0x00};
    compact_frame[1] = std::byte{0x00};
    compact_frame[2] = std::byte{0xff};
    compact_frame[3] = std::byte{0xff};
    if (!compact_backend->initialize(error) ||
        !compact_backend->enqueue_latest(
            compact_frame, first_damage, PixelFormat::xrgb8888,
            UpdateMode::color, 80, {}, false, false, 0, error) ||
        !compact_observed->wait_entered(std::chrono::seconds(1))) {
        std::cerr << "cannot establish compact owner slot: " << error << '\n';
        return 1;
    }
    compact_observed->release();
    if (!wait_for_queue(*compact_backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 1;
        }, std::chrono::seconds(1)) ||
        compact_observed->last_format() != PixelFormat::rgb565 ||
        compact_observed->last_frame_size() !=
            static_cast<std::size_t>(kDisplayWidth) * kDisplayHeight * 2U ||
        compact_observed->last_byte() != std::byte{0x00} ||
        compact_observed->last_second_byte() != std::byte{0xf8}) {
        std::cerr << "compact owner slot did not preserve an RGB565 red pixel\n";
        return 1;
    }

    // The picker can change policy while an older colour frame is pending
    // behind an executing waveform. The owner must apply the newest output
    // contract at its final dispatch boundary, not the value captured when
    // that pending frame entered the mailbox.
    auto switch_implementation = std::make_unique<BlockingBackend>();
    auto* switch_observed = switch_implementation.get();
    auto switch_backend = make_thread_owned_backend(
        std::move(switch_implementation), std::chrono::milliseconds{0});
    if (!switch_backend->initialize(error) ||
        !switch_backend->enqueue_latest(
            first, first_damage, PixelFormat::xrgb8888, UpdateMode::color,
            90, {}, false, false, 0, error) ||
        !switch_observed->wait_entered(std::chrono::seconds(1)) ||
        !switch_backend->enqueue_latest(
            second, second_damage, PixelFormat::xrgb8888, UpdateMode::color,
            91, {}, false, false, 0, error)) {
        std::cerr << "cannot establish queued mode-switch fixture: " << error
                  << '\n';
        return 1;
    }
    switch_backend->set_monochrome_output(true);
    switch_observed->release();
    if (!wait_for_queue(*switch_backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 2;
        }, std::chrono::seconds(1)) ||
        switch_observed->last_sequence() != 91 ||
        !switch_observed->last_monochrome_output()) {
        std::cerr << "pending colour frame ignored the newer monochrome contract\n";
        return 1;
    }

    // Screen-off can arrive while Android's black blanking frame is waiting
    // behind an active panel operation. Standby composition must atomically
    // discard that frame and its inherited full-refresh debt, then run before
    // any lower-priority work on the last pixels that really reached glass.
    auto standby_implementation = std::make_unique<BlockingBackend>();
    auto* standby_observed = standby_implementation.get();
    auto standby_backend = make_thread_owned_backend(
        std::move(standby_implementation), std::chrono::milliseconds{0});
    if (!standby_backend->initialize(error) ||
        !standby_backend->enqueue_latest(
            first, first_damage, PixelFormat::xrgb8888, UpdateMode::color,
            100, {}, false, false, 0, error) ||
        !standby_observed->wait_entered(std::chrono::seconds(1)) ||
        !standby_backend->enqueue_latest(
            second, whole_panel, PixelFormat::xrgb8888,
            UpdateMode::color_full, 101, {}, false, false, 0, error) ||
        !wait_for_queue(*standby_backend, [](const PanelQueueSnapshot& state) {
            return state.executing && state.pending && state.full_refresh_owed;
        }, std::chrono::seconds(1))) {
        std::cerr << "cannot establish standby cancellation fixture: " << error
                  << '\n';
        return 1;
    }
    const std::array<std::byte, 4> transparent_overlay{};
    bool standby_result = false;
    std::string standby_error;
    std::thread standby_presenter([&] {
        standby_result = standby_backend->present_standby_overlay(
            transparent_overlay, 0, standby_error);
    });
    if (!wait_for_queue(*standby_backend, [](const PanelQueueSnapshot& state) {
            return state.executing && !state.pending &&
                   !state.full_refresh_owed && state.canceled == 1;
        }, std::chrono::seconds(1))) {
        standby_observed->release();
        standby_presenter.join();
        std::cerr << "standby did not cancel the queued blanking frame\n";
        return 1;
    }
    standby_observed->release();
    standby_presenter.join();
    const auto standby_state = standby_backend->panel_queue();
    if (!standby_result || !standby_error.empty() ||
        !standby_observed->standby_overlay_presented() ||
        standby_observed->last_sequence() != 100 ||
        standby_state.executing || standby_state.pending ||
        standby_state.completed != 1) {
        std::cerr << "standby overlay did not preserve the submitted panel frame: "
                  << standby_error << '\n';
        return 1;
    }

    // A full pigment cleanup is still the correct actuator when entering
    // Monochrome, clean, but its framebuffer must contain no chroma. Exercise
    // the real simulator copy path (including the compact RGB565 owner slot),
    // not only the policy flag which selects it.
    const auto mono_output = std::filesystem::temp_directory_path() /
        ("rm-mono-clean-panel-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    auto mono_backend = make_simulator_backend(mono_output.string(), true);
    std::vector<std::byte> coloured(
        static_cast<std::size_t>(kDisplayStride) * kDisplayHeight);
    for (std::size_t offset = 0; offset < coloured.size();
         offset += kBytesPerPixel) {
        coloured[offset] = std::byte{0x10};
        coloured[offset + 1U] = std::byte{0x40};
        coloured[offset + 2U] = std::byte{0xe0};
        coloured[offset + 3U] = std::byte{0xff};
    }
    const std::vector<Rect> whole{{
        0, 0, static_cast<std::int32_t>(kDisplayWidth),
        static_cast<std::int32_t>(kDisplayHeight)}};
    mono_backend->set_monochrome_output(true);
    if (!mono_backend->initialize(error) ||
        !mono_backend->enqueue_latest(
            coloured, whole, PixelFormat::xrgb8888, UpdateMode::color_full,
            900, {}, true, false, 0, error) ||
        !wait_for_queue(*mono_backend, [](const PanelQueueSnapshot& state) {
            return !state.executing && !state.pending && state.completed == 1;
        }, std::chrono::seconds(2))) {
        std::cerr << "cannot render monochrome full-clean fixture: " << error
                  << '\n';
        return 1;
    }
    mono_backend.reset();
    std::ifstream ppm(mono_output / "frame-900.ppm", std::ios::binary);
    std::string magic;
    int width = 0;
    int height = 0;
    int maximum = 0;
    ppm >> magic >> width >> height >> maximum;
    ppm.get();
    char rgb[3]{};
    ppm.read(rgb, sizeof(rgb));
    const auto red = static_cast<unsigned char>(rgb[0]);
    const auto green = static_cast<unsigned char>(rgb[1]);
    const auto blue = static_cast<unsigned char>(rgb[2]);
    std::error_code cleanup_error;
    std::filesystem::remove_all(mono_output, cleanup_error);
    if (!ppm || magic != "P6" || width != static_cast<int>(kDisplayWidth) ||
        height != static_cast<int>(kDisplayHeight) || maximum != 255 ||
        red != green || green != blue) {
        std::cerr << "color-full monochrome output retained chroma: "
                  << static_cast<unsigned>(red) << ','
                  << static_cast<unsigned>(green) << ','
                  << static_cast<unsigned>(blue) << '\n';
        return 1;
    }

    // Freeze is an owner-thread barrier, not a flag changed concurrently with
    // an active Quill call. The active update must finish first so its complete
    // target - including a late launcher/icon frame - is inside the snapshot.
    auto barrier_implementation = std::make_unique<BlockingBackend>();
    auto* barrier_observed = barrier_implementation.get();
    auto barrier_backend = make_thread_owned_backend(
        std::move(barrier_implementation));
    if (!barrier_backend->initialize(error) ||
        !barrier_backend->enqueue_latest(
            first, first_damage, PixelFormat::xrgb8888,
            UpdateMode::color, 900, {}, false, false, 0, error) ||
        !barrier_observed->wait_entered(std::chrono::seconds(1))) {
        std::cerr << "cannot establish standby-freeze barrier: " << error << '\n';
        return 1;
    }
    std::atomic<bool> freeze_returned{};
    std::thread freeze_thread([&] {
        barrier_backend->set_standby_base_frozen(true);
        freeze_returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    if (freeze_returned.load() || barrier_observed->standby_freeze_calls() != 0) {
        barrier_observed->release();
        freeze_thread.join();
        std::cerr << "standby freeze overtook an active panel update\n";
        return 1;
    }
    barrier_observed->release();
    freeze_thread.join();
    if (!freeze_returned.load() || !barrier_observed->standby_base_frozen() ||
        barrier_observed->standby_freeze_calls() != 1) {
        std::cerr << "standby freeze did not run after the active panel update\n";
        return 1;
    }
    barrier_backend.reset();

    // Paper Pro Move's Power-HAL latch freezes a panel-authoritative shadow
    // before SurfaceFlinger can publish its black screen-off client target.
    // Prove a later successful black presentation cannot become the backing
    // image for the transparent/default standby marker.
    const auto standby_output = std::filesystem::temp_directory_path() /
        ("rm-standby-frozen-base-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    auto frozen_backend = make_simulator_backend(
        standby_output.string(), true, true);
    std::vector<std::byte> standby_frame(
        static_cast<std::size_t>(kDisplayStride) * kDisplayHeight);
    for (std::size_t offset = 0; offset < standby_frame.size();
         offset += kBytesPerPixel) {
        standby_frame[offset] = std::byte{0x22};
        standby_frame[offset + 1U] = std::byte{0x66};
        standby_frame[offset + 2U] = std::byte{0xcc};
        standby_frame[offset + 3U] = std::byte{0xff};
    }
    std::vector<std::byte> transparent_standby_overlay(
        static_cast<std::size_t>(kDisplayWidth) * kDisplayHeight * 4U);
    if (!frozen_backend->initialize(error) ||
        !frozen_backend->update(
            standby_frame, whole, PixelFormat::xrgb8888, UpdateMode::color,
            910, error)) {
        std::cerr << "cannot seed frozen standby base: " << error << '\n';
        return 1;
    }
    frozen_backend->set_standby_base_frozen(true);
    std::fill(standby_frame.begin(), standby_frame.end(), std::byte{0});
    if (!frozen_backend->update(
            standby_frame, whole, PixelFormat::xrgb8888, UpdateMode::color,
            911, error) ||
        !frozen_backend->present_standby_overlay(
            transparent_standby_overlay, 912, error)) {
        std::cerr << "cannot render transparent standby over frozen base: "
                  << error << '\n';
        return 1;
    }
    frozen_backend.reset();
    std::ifstream standby_ppm(standby_output / "frame-912.ppm",
                              std::ios::binary);
    standby_ppm >> magic >> width >> height >> maximum;
    standby_ppm.get();
    standby_ppm.read(rgb, sizeof(rgb));
    std::filesystem::remove_all(standby_output, cleanup_error);
    if (!standby_ppm || magic != "P6" ||
        width != static_cast<int>(kDisplayWidth) ||
        height != static_cast<int>(kDisplayHeight) || maximum != 255 ||
        static_cast<unsigned char>(rgb[0]) != 0xcc ||
        static_cast<unsigned char>(rgb[1]) != 0x66 ||
        static_cast<unsigned char>(rgb[2]) != 0x22) {
        std::cerr << "transparent standby used the post-freeze black frame\n";
        return 1;
    }
    // Startup must not hold the frame broker behind a physical colour clean.
    // The queued startup snapshot is immutable, cannot be replaced by normal
    // traffic, and completion (not enqueue) is the input-release boundary.
    auto startup_implementation = std::make_unique<BlockingBackend>();
    auto* startup_observed = startup_implementation.get();
    auto startup_backend = make_thread_owned_backend(std::move(startup_implementation));
    if (!startup_backend->initialize(error)) return 1;
    startup_backend->set_output_suppressed(true);
    PanelJobContext startup_context;
    startup_context.monochrome_output = true;
    startup_context.full_refresh_cause = FullRefreshCause::resume;
    startup_context.cleanup_method = PanelCleanupMethod::color_full;
    auto startup_frame = first;
    auto startup_completion = startup_backend->release_startup_frame(
        startup_frame, PixelFormat::xrgb8888, 1000, {}, startup_context);
    if (!startup_observed->wait_entered(std::chrono::seconds(1))) {
        startup_observed->release();
        std::cerr << "startup release did not reach the panel owner\n";
        return 1;
    }
    std::fill(startup_frame.begin(), startup_frame.end(), std::byte{99});
    auto duplicate = startup_backend->release_startup_frame(
        first, PixelFormat::xrgb8888, 1001, {}, startup_context);
    if (duplicate.get().success ||
        startup_completion.wait_for(std::chrono::milliseconds(20)) !=
            std::future_status::timeout) {
        startup_observed->release();
        std::cerr << "startup released input before the panel completed\n";
        return 1;
    }
    startup_observed->release();
    const auto startup_result = startup_completion.get();
    if (!startup_result.success || startup_result.completed_ns == 0 ||
        startup_observed->last_byte() != first.front() ||
        startup_observed->last_mode() != UpdateMode::color_full ||
        !startup_observed->last_monochrome_output()) {
        std::cerr << "startup clean lost its owned frame or output contract\n";
        return 1;
    }
    startup_backend->set_output_suppressed(true);
    startup_observed->block();
    auto next_startup = startup_backend->release_startup_frame(
        first, PixelFormat::xrgb8888, 1002, {}, startup_context);
    if (!startup_observed->wait_entered(std::chrono::seconds(1))) {
        startup_observed->release();
        return 1;
    }
    const auto startup_enqueue_begin = std::chrono::steady_clock::now();
    if (!startup_backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                        UpdateMode::color, 1003, {}, false, false, 0,
                                        error) ||
        std::chrono::steady_clock::now() - startup_enqueue_begin >
            std::chrono::milliseconds(500)) {
        startup_observed->release();
        std::cerr << "live frames blocked behind the startup clean\n";
        return 1;
    }
    startup_observed->release();
    if (!next_startup.get().success ||
        !wait_for_queue(*startup_backend, [](const PanelQueueSnapshot& state) {
            return state.completed_sequence == 1003;
        }, std::chrono::seconds(2))) {
        std::cerr << "startup lost a late clock/layout update\n";
        return 1;
    }
    const auto startup_completions = startup_backend->take_panel_completions();
    if (startup_completions.size() != 3 ||
        startup_completions[0].sequence != 1000 ||
        startup_completions[1].sequence != 1002 ||
        startup_completions[2].sequence != 1003) {
        std::cerr << "startup and live-frame completions lost owner order\n";
        return 1;
    }
    startup_backend->set_output_suppressed(true);
    startup_observed->block();
    startup_observed->fail_next();
    auto failed_startup = startup_backend->release_startup_frame(
        first, PixelFormat::xrgb8888, 1004, {}, startup_context);
    if (!startup_observed->wait_entered(std::chrono::seconds(1)) ||
        !startup_backend->enqueue_latest(second, second_damage, PixelFormat::xrgb8888,
                                        UpdateMode::color, 1005, {}, false, false, 0,
                                        error)) {
        startup_observed->release();
        return 1;
    }
    startup_observed->release();
    if (failed_startup.get().success || startup_backend->panel_queue().pending ||
        !startup_backend->take_panel_completions().empty()) {
        std::cerr << "failed startup clean allowed queued partials to escape\n";
        return 1;
    }
    std::cout << "Panel latest-frame queue tests passed\n";
    return 0;
}
