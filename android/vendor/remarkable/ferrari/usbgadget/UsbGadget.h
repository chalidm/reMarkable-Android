/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright (C) 2026 Chalid Raqami */
#pragma once

#include <android/hardware/usb/gadget/1.0/IUsbGadget.h>

namespace vendor::remarkable::usbgadget {

using ::android::sp;
using ::android::hardware::Return;
using ::android::hardware::usb::gadget::V1_0::IUsbGadget;
using ::android::hardware::usb::gadget::V1_0::IUsbGadgetCallback;

class UsbGadget : public IUsbGadget {
  public:
    Return<void> setCurrentUsbFunctions(uint64_t functions,
                                        const sp<IUsbGadgetCallback>& callback,
                                        uint64_t timeout) override;
    Return<void> getCurrentUsbFunctions(const sp<IUsbGadgetCallback>& callback) override;
};

}  // namespace vendor::remarkable::usbgadget
