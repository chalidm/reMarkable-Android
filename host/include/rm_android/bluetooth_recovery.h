/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Chalid Raqami */
#pragma once

#include <chrono>

namespace rm_android {

enum class BluetoothRecoveryDecision { none, regular, immediate };

// A radio power cycle briefly removes Wi-Fi, so normal recovery is rate
// limited. There is one narrow exception: a cycle that passes the broker's
// basic HCI probe can still fail Android's fuller controller startup. Treat a
// failed claim or a short-lived guest session during that validation window as
// evidence that the first cycle did not finish the job, and permit exactly one
// immediate second cycle. A stable session consumes that exception.
class BluetoothRecoveryPolicy {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit BluetoothRecoveryPolicy(
        Clock::duration cooldown = std::chrono::minutes(5),
        Clock::duration validation_window = std::chrono::seconds(15))
        : cooldown_(cooldown), validation_window_(validation_window) {}

    BluetoothRecoveryDecision decide(TimePoint now, bool recovery_candidate) const {
        if (forced_immediate_) return BluetoothRecoveryDecision::immediate;
        if (!recovery_candidate) return BluetoothRecoveryDecision::none;
        if (validating_ && immediate_available_)
            return BluetoothRecoveryDecision::immediate;
        return now >= next_regular_
                   ? BluetoothRecoveryDecision::regular
                   : BluetoothRecoveryDecision::none;
    }

    void note_recovery_finished(TimePoint now, BluetoothRecoveryDecision decision,
                                bool succeeded) {
        next_regular_ = now + cooldown_;
        forced_immediate_ = false;
        attached_ = false;
        validating_ = succeeded;
        immediate_available_ =
            succeeded && decision == BluetoothRecoveryDecision::regular;
    }

    void note_guest_attached(TimePoint now) {
        if (!validating_) return;
        attached_ = true;
        attached_at_ = now;
    }

    // Returns true when a short failed startup earned the one immediate retry.
    bool note_guest_session_ended(TimePoint now, bool failed,
                                  bool bluetooth_expected_on) {
        if (!validating_) return false;
        const bool early = attached_ && now - attached_at_ < validation_window_;
        attached_ = false;
        if (early && failed && bluetooth_expected_on && immediate_available_) {
            forced_immediate_ = true;
            return true;
        }

        // A stable session proves the recovery. An intentional shutdown, or a
        // second failed validation after the exception was spent, must not
        // retain stale validation state.
        validating_ = false;
        immediate_available_ = false;
        forced_immediate_ = false;
        return false;
    }

private:
    Clock::duration cooldown_;
    Clock::duration validation_window_;
    TimePoint next_regular_{TimePoint::min()};
    TimePoint attached_at_{};
    bool validating_{false};
    bool immediate_available_{false};
    bool forced_immediate_{false};
    bool attached_{false};
};

} // namespace rm_android
