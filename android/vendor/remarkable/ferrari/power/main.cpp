// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
#include "Power.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <string>

using aidl::android::hardware::power::ferrari::Power;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto power = ndk::SharedRefBase::make<Power>();
    const std::string instance = std::string(Power::descriptor) + "/default";
    const binder_status_t status =
        AServiceManager_addService(power->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("power: cannot register %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;
}
