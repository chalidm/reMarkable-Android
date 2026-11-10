// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/motion_mode.hpp"

#include <algorithm>

namespace rm::android {

namespace {

std::uint64_t deadline_after(std::uint64_t anchor, std::uint64_t interval) noexcept {
    if (interval == 0) return anchor;
    if (anchor > UINT64_MAX - interval) return UINT64_MAX;
    return anchor + interval;
}

} // namespace

MotionMode::MotionMode(MotionConfig config) : config_(config) {
    config_.maximum_consecutive_drops =
        std::max<std::uint32_t>(1, config_.maximum_consecutive_drops);
}

bool MotionMode::cancel() noexcept {
    const bool was_active = active();
    state_ = MotionState::idle;
    terminal_sequence_ = 0;
    tail_deadline_ns_ = 0;
    forced_terminal_ = false;
    consecutive_drops_ = 0;
    return was_active;
}

bool MotionMode::stale(const MotionObservation& observation) const noexcept {
    if (observation.producer_now_ns == 0) return false;
    if (observation.drag_started_ns != 0 &&
        observation.producer_now_ns < observation.drag_started_ns)
        return true;
    return observation.host_now_ns >= observation.producer_now_ns &&
           observation.host_now_ns - observation.producer_now_ns >
               config_.maximum_frame_age_ns;
}

MotionDecision MotionMode::observe(const MotionObservation& observation) {
    if (!config_.enabled || !observation.repaint_ack_supported ||
        observation.force_full || observation.disqualified) {
        const bool exited = cancel();
        return {.exited = exited, .state = state_};
    }

    // Keep the exact tail cancellable until its panel sequence has really
    // completed. If a producer resumes first, that frame is a fling
    // continuation even without a finger and must absorb the pending repair.
    if (state_ == MotionState::terminal_repair && terminal_sequence_ != 0 &&
        observation.panel_completed_sequence >= terminal_sequence_) {
        state_ = MotionState::idle;
        terminal_sequence_ = 0;
        forced_terminal_ = false;
        tail_deadline_ns_ = 0;
    }
    const bool terminal_pending = state_ == MotionState::terminal_repair;

    // A session cannot outlive the touch that started it by more than one
    // full tail-and-terminal cycle. Without this bound, a forced terminal
    // whose suppression released could be "resumed" by a continuously
    // animating producer, re-arming tails and re-earning ghost-debt flashes
    // with nobody touching the glass. A terminal already admitted is left to
    // complete; the bound only stops the session from continuing.
    if (active() && !observation.finger_down && !observation.drag_active &&
        observation.last_touch_ns != 0 &&
        observation.host_now_ns > observation.last_touch_ns) {
        const auto no_touch_budget = config_.maximum_tail_ns * 2 +
                                     config_.forced_terminal_allowance_ns;
        if (observation.host_now_ns - observation.last_touch_ns > no_touch_budget) {
            const bool exited = cancel();
            return {.exited = exited, .state = state_};
        }
    }

    bool entered = false;
    if (state_ == MotionState::idle) {
        if (!observation.drag_active)
            return {.state = state_};
        state_ = MotionState::dragging;
        tail_deadline_ns_ = 0;
        entered = true;
    } else if (observation.drag_active) {
        state_ = MotionState::dragging;
        tail_deadline_ns_ = 0;
        forced_terminal_ = false;
    } else if (!observation.finger_down && !terminal_pending) {
        state_ = MotionState::fling_tail;
        if (tail_deadline_ns_ == 0) {
            const auto anchor = observation.last_touch_ns != 0 &&
                    observation.last_touch_ns <= observation.host_now_ns
                ? observation.last_touch_ns
                : observation.host_now_ns;
            tail_deadline_ns_ = deadline_after(anchor, config_.maximum_tail_ns);
        }
    }

    // The bounded tail exists specifically for producers which never become
    // quiet. Do not let the same unrelated animation frames immediately
    // cancel it again. The terminal buffer is already queued; acknowledge
    // later buffers without requesting more repaints until it reaches glass.
    // A new physical interaction still takes the ordinary cancellation path
    // below, so touch responsiveness is unchanged.
    // The suppression is itself bounded. A forced terminal can be admitted and
    // still never reach the panel - a touch bumping the interaction generation
    // between admission and present has the backend reject it as stale - and
    // without an expiry that would drop every later frame until the next
    // touch. Releasing the guard lets the ordinary cancellation below re-arm
    // the tail, so the repair is retried rather than lost.
    if (terminal_pending && forced_terminal_ && !observation.finger_down &&
        !observation.drag_active) {
        if (tail_deadline_ns_ != 0 && observation.host_now_ns >= tail_deadline_ns_)
            forced_terminal_ = false;
        else
            return {.action = MotionAction::drop, .state = state_};
    }

    if (terminal_pending && !observation.exact_repair) {
        state_ = observation.drag_active ? MotionState::dragging
                                         : MotionState::fling_tail;
        terminal_sequence_ = 0;
        forced_terminal_ = false;
        tail_deadline_ns_ = observation.drag_active
            ? 0
            : deadline_after(observation.host_now_ns, config_.maximum_tail_ns);
        consecutive_drops_ = 0;
        return {.action = observation.finger_down && !observation.drag_active
                              ? MotionAction::drop : MotionAction::fast,
                .request_repaint = true,
                .absorbed_repair = true,
                .resumed_fling = true,
                .state = state_};
    }

    const bool bounded_tail_repair = !observation.exact_repair &&
        state_ == MotionState::fling_tail && !observation.finger_down &&
        !observation.drag_active && tail_deadline_ns_ != 0 &&
        observation.host_now_ns >= tail_deadline_ns_;
    if (observation.exact_repair || bounded_tail_repair) {
        if (observation.drag_active) {
            state_ = MotionState::dragging;
            terminal_sequence_ = 0;
            tail_deadline_ns_ = 0;
            forced_terminal_ = false;
            consecutive_drops_ = 0;
            return {.action = MotionAction::fast,
                    .request_repaint = true,
                    .entered = entered,
                    .absorbed_repair = true,
                    .resumed_fling = terminal_pending,
                    .state = state_};
        }
        if (observation.finger_down) {
            // A quiet-tail packet can race the next touch before that touch
            // has crossed drag slop. Do not start a quality waveform under a
            // finger which may move; discard it from metadata and rearm the
            // exact tail. A true tap merely delays repair by one debounce.
            state_ = MotionState::fling_tail;
            terminal_sequence_ = 0;
            forced_terminal_ = false;
            tail_deadline_ns_ = deadline_after(
                observation.host_now_ns, config_.maximum_tail_ns);
            consecutive_drops_ = 0;
            return {.action = MotionAction::drop,
                    .request_repaint = true,
                    .absorbed_repair = true,
                    .resumed_fling = terminal_pending,
                    .state = state_};
        }
        state_ = MotionState::terminal_repair;
        terminal_sequence_ = observation.frame_sequence;
        forced_terminal_ = bounded_tail_repair;
        // Only a forced terminal carries a deadline: it is the one that
        // suppresses its own cancellation, so it is the one that needs an
        // expiry. A guest-requested terminal is cancellable already. The
        // expiry must outlast the whole-panel waveform the terminal typically
        // executes, or the suppression releases mid-flash and the session is
        // resumed by frames that only exist because the screen animates.
        tail_deadline_ns_ = bounded_tail_repair
            ? deadline_after(observation.host_now_ns,
                             config_.maximum_tail_ns +
                                 config_.forced_terminal_allowance_ns)
            : 0;
        consecutive_drops_ = 0;
        return {.action = MotionAction::terminal_repair,
                .entered = entered,
                .exited = true,
                .quality_settle = true,
                .force_exact_repair = bounded_tail_repair,
                .state = state_};
    }

    if (stale(observation) &&
        consecutive_drops_ < config_.maximum_consecutive_drops) {
        ++consecutive_drops_;
        return {.action = MotionAction::drop,
                .request_repaint = true,
                .entered = entered,
                .stale_drop = true,
                .state = state_};
    }

    consecutive_drops_ = 0;
    return {.action = MotionAction::fast,
            .request_repaint = true,
            .entered = entered,
            .state = state_};
}

} // namespace rm::android
