// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/bluetooth_recovery.h"

#include <chrono>
#include <iostream>

namespace {

using rm_android::BluetoothRecoveryDecision;
using rm_android::BluetoothRecoveryPolicy;

bool expect(bool condition, const char* message) {
    if (!condition) std::cerr << message << '\n';
    return condition;
}

} // namespace

int main() {
    using namespace std::chrono_literals;
    const auto start = BluetoothRecoveryPolicy::TimePoint{};
    bool ok = true;

    BluetoothRecoveryPolicy claim_policy(5min, 15s);
    ok &= expect(claim_policy.decide(start, true) ==
                     BluetoothRecoveryDecision::regular,
                 "initial proven failure did not permit regular recovery");
    claim_policy.note_recovery_finished(start, BluetoothRecoveryDecision::regular,
                                        true);
    ok &= expect(claim_policy.decide(start + 2s, true) ==
                     BluetoothRecoveryDecision::immediate,
                 "failed post-recovery claim did not earn immediate retry");
    claim_policy.note_recovery_finished(start + 2s,
                                        BluetoothRecoveryDecision::immediate, true);
    ok &= expect(claim_policy.decide(start + 4s, true) ==
                     BluetoothRecoveryDecision::none,
                 "more than one immediate retry was permitted");
    ok &= expect(claim_policy.decide(start + 5min + 3s, true) ==
                     BluetoothRecoveryDecision::regular,
                 "regular recovery did not resume after cooldown");

    BluetoothRecoveryPolicy session_policy(5min, 15s);
    session_policy.note_recovery_finished(start, BluetoothRecoveryDecision::regular,
                                          true);
    session_policy.note_guest_attached(start + 1s);
    ok &= expect(session_policy.note_guest_session_ended(start + 5s, true, true),
                 "short failed guest startup did not schedule immediate retry");
    ok &= expect(session_policy.decide(start + 5s, false) ==
                     BluetoothRecoveryDecision::immediate,
                 "scheduled immediate retry still required a new claim failure");

    BluetoothRecoveryPolicy stable_policy(5min, 15s);
    stable_policy.note_recovery_finished(start, BluetoothRecoveryDecision::regular,
                                         true);
    stable_policy.note_guest_attached(start + 1s);
    ok &= expect(!stable_policy.note_guest_session_ended(start + 20s, true, true),
                 "stable guest session incorrectly earned immediate retry");
    ok &= expect(stable_policy.decide(start + 20s, true) ==
                     BluetoothRecoveryDecision::none,
                 "stable session bypassed radio cooldown");

    BluetoothRecoveryPolicy disabled_policy(5min, 15s);
    disabled_policy.note_recovery_finished(start, BluetoothRecoveryDecision::regular,
                                           true);
    disabled_policy.note_guest_attached(start + 1s);
    ok &= expect(!disabled_policy.note_guest_session_ended(start + 3s, true, false),
                 "intentional Bluetooth-off detach earned a recovery");

    return ok ? 0 : 1;
}
