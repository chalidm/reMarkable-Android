// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
#include "UsbGadget.h"

#include <hidl/HidlTransportSupport.h>
#include <log/log.h>

using ::android::hardware::configureRpcThreadpool;
using ::android::hardware::joinRpcThreadpool;
using ::vendor::remarkable::usbgadget::UsbGadget;

int main() {
    configureRpcThreadpool(1, true /* callerWillJoin */);
    ::android::sp<UsbGadget> service = new UsbGadget();
    if (service->registerAsService() != ::android::OK) {
        ALOGE("cannot register the ferrari USB gadget HAL");
        return 1;
    }
    joinRpcThreadpool();
    return 1;
}
