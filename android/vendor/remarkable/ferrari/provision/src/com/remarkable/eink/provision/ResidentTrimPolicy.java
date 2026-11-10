// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.provision;

/** Reconcile observed state, never a historical "completed" counter. */
final class ResidentTrimPolicy {
    private ResidentTrimPolicy() {}

    enum State { ABSENT, DISABLED, USER_ENABLED, PENDING, UNKNOWN }

    static State classify(boolean installed, int enabledSetting) {
        if (!installed) return State.ABSENT;
        // PackageManager COMPONENT_ENABLED_STATE_* values, kept free of Android
        // imports so the exact policy is exercised by host-side Java tests.
        switch (enabledSetting) {
            case 0: return State.PENDING;
            case 1: return State.USER_ENABLED;
            case 2: case 3: case 4: return State.DISABLED;
            default: return State.UNKNOWN;
        }
    }

    static int next(State[] states) {
        for (int i = 0; i < states.length; i++)
            if (states[i] == State.PENDING) return i;
        return -1;
    }

    static int completed(State[] states) {
        int count = 0;
        for (State state : states)
            if (state == State.ABSENT || state == State.DISABLED
                    || state == State.USER_ENABLED) count++;
        return count;
    }
}
