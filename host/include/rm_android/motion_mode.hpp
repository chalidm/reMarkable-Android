// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>

namespace rm::android {

struct MotionConfig {
    bool enabled{true};
    // Frames older than the interaction are acknowledged from metadata alone
    // until HWC's replaceable queue exposes its newest buffer. A finite cap is
    // a fail-open guard for a producer with a broken timestamp.
    std::uint64_t maximum_frame_age_ns{120'000'000ULL};
    std::uint32_t maximum_consecutive_drops{8};
    // A producer which keeps submitting unrelated animation frames can keep
    // rearming HWC's quiet-tail timer forever. Bound that wait from the last
    // physical touch report. Once this fail-safe fires, only a new physical
    // interaction may cancel it; treating every later app frame as motion
    // would recreate the starvation it is meant to stop.
    std::uint64_t maximum_tail_ns{1'200'000'000ULL};
    // How long a forced terminal's cancellation suppression survives past its
    // admission, covering the whole-panel waveform it typically carries.
    // Reusing maximum_tail_ns here (1.2 s) was SHORTER than a color-full
    // execution (~2 s): the suppression expired while the flash was still on
    // the panel, the next animation frame "resumed the fling", the resumed
    // session repainted the moved region mono-fast at the animation's rate,
    // re-earned the ghost-debt flash, and one scroll on a screen that keeps
    // animating became a whole-panel flash every two seconds, forever.
    std::uint64_t forced_terminal_allowance_ns{3'000'000'000ULL};
};

enum class MotionState {
    idle,
    dragging,
    fling_tail,
    terminal_repair,
};

enum class MotionAction {
    normal,
    fast,
    drop,
    terminal_repair,
};

struct MotionObservation {
    std::uint64_t host_now_ns{};
    std::uint64_t producer_now_ns{};
    std::uint64_t drag_started_ns{};
    std::uint64_t last_touch_ns{};
    std::uint64_t frame_sequence{};
    std::uint64_t panel_completed_sequence{};
    bool repaint_ack_supported{};
    bool exact_repair{};
    bool force_full{};
    bool disqualified{};
    bool finger_down{};
    bool drag_active{};
};

struct MotionDecision {
    MotionAction action{MotionAction::normal};
    bool request_repaint{};
    bool entered{};
    bool exited{};
    bool quality_settle{};
    bool absorbed_repair{};
    bool resumed_fling{};
    bool stale_drop{};
    // The guest did not mark this frame exact, but the bounded no-touch tail
    // expired. The caller must scan the complete buffer and carry the exact
    // repair hint through the ordinary terminal presentation path.
    bool force_exact_repair{};
    MotionState state{MotionState::idle};
};

// Interaction-driven latest-frame policy. A real finger drag is the sole
// production entry signal; frame cadence cannot mistake app animations for
// scrolling. HWC's repaint acknowledgement supplies the quiet-tail event: it
// is rearmed by every drag/fling frame and eventually returns one exact frame,
// which becomes the single terminal quality repair.
class MotionMode {
public:
    explicit MotionMode(MotionConfig config);

    [[nodiscard]] MotionDecision observe(const MotionObservation& observation);
    [[nodiscard]] bool cancel() noexcept;
    [[nodiscard]] bool active() const noexcept {
        return state_ == MotionState::dragging || state_ == MotionState::fling_tail;
    }
    [[nodiscard]] MotionState state() const noexcept { return state_; }
    [[nodiscard]] bool owns_terminal(std::uint64_t sequence) const noexcept {
        return state_ == MotionState::terminal_repair &&
               terminal_sequence_ == sequence;
    }

private:
    [[nodiscard]] bool stale(const MotionObservation& observation) const noexcept;

    MotionConfig config_;
    MotionState state_{MotionState::idle};
    std::uint64_t terminal_sequence_{};
    std::uint64_t tail_deadline_ns_{};
    bool forced_terminal_{};
    std::uint32_t consecutive_drops_{};
};

} // namespace rm::android
