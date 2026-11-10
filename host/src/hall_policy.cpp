// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/hall_policy.hpp"

namespace rm::android::hall {

Transition SwitchTracker::observe_lid(bool closed) {
    if (!lid_closed_) {
        lid_closed_ = closed;
        return Transition::none;
    }
    if (*lid_closed_ == closed) return Transition::none;
    lid_closed_ = closed;
    return closed ? Transition::lid_closed : Transition::lid_opened;
}

Transition SwitchTracker::observe_pen(bool inserted) {
    if (!pen_inserted_) {
        pen_inserted_ = inserted;
        return Transition::none;
    }
    if (*pen_inserted_ == inserted) return Transition::none;
    pen_inserted_ = inserted;
    return inserted ? Transition::pen_inserted : Transition::pen_removed;
}

}  // namespace rm::android::hall
