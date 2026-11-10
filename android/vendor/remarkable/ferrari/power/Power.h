/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright (C) 2026 Chalid Raqami */
#pragma once

#include <aidl/android/hardware/power/BnPower.h>

#include <memory>
#include <vector>

namespace aidl::android::hardware::power::ferrari {

class Power final : public BnPower {
public:
    ndk::ScopedAStatus setMode(Mode type, bool enabled) override;
    ndk::ScopedAStatus isModeSupported(Mode type, bool* supported) override;
    ndk::ScopedAStatus setBoost(Boost type, int32_t duration_ms) override;
    ndk::ScopedAStatus isBoostSupported(Boost type, bool* supported) override;
    ndk::ScopedAStatus createHintSession(
        int32_t tgid, int32_t uid, const std::vector<int32_t>& thread_ids,
        int64_t duration_nanos,
        std::shared_ptr<IPowerHintSession>* session) override;
    ndk::ScopedAStatus getHintSessionPreferredRate(int64_t* nanoseconds) override;
};

} // namespace aidl::android::hardware::power::ferrari
