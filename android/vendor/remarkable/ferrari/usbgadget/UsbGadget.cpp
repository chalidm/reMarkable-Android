// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
#include "UsbGadget.h"

#include <android/hardware/usb/gadget/1.0/types.h>
#include <log/log.h>

#include <cerrno>
#include <cstring>
#include <string>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace vendor::remarkable::usbgadget {
namespace {

using ::android::hardware::usb::gadget::V1_0::GadgetFunction;
using ::android::hardware::usb::gadget::V1_0::Status;

constexpr char kControlSocket[] = "/dev/remarkable/usb-control.sock";
// The framework allows 2500 ms before it reverts the switch; leave headroom
// for the callback transaction itself.
constexpr int kSocketTimeoutMs = 2200;

// Functions the host can actually provide. ADB is accepted but needs no host
// action: adbd serves over the network, and AOSP usbd requests ADB on every
// boot, which must not fail the whole switch.
constexpr uint64_t kHostFunctions = static_cast<uint64_t>(GadgetFunction::MTP);
constexpr uint64_t kAcceptedFunctions =
    kHostFunctions | static_cast<uint64_t>(GadgetFunction::ADB);

// One-line JSON-RPC over the host control socket, the Lights/Power idiom.
bool host_call(const std::string& request, std::string& reply) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    timeval timeout{kSocketTimeoutMs / 1000, (kSocketTimeoutMs % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    static_assert(sizeof(kControlSocket) <= sizeof(address.sun_path));
    memcpy(address.sun_path, kControlSocket, sizeof(kControlSocket));
    bool ok = false;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        const std::string line = request + "\n";
        if (::send(fd, line.data(), line.size(), MSG_NOSIGNAL) ==
            static_cast<ssize_t>(line.size())) {
            char buffer[512];
            const ssize_t count = ::recv(fd, buffer, sizeof(buffer) - 1, 0);
            if (count > 0) {
                reply.assign(buffer, static_cast<size_t>(count));
                ok = reply.find("\"result\"") != std::string::npos;
            }
        }
    }
    ::close(fd);
    return ok;
}

bool host_set_mtp(bool enabled) {
    std::string reply;
    return host_call(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,"
                                 "\"method\":\"usb.setFunctions\",\"params\":{\"mtp\":") +
                         (enabled ? "1" : "0") + "}}",
                     reply);
}

bool host_get_mtp(bool& enabled) {
    std::string reply;
    if (!host_call("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"usb.getFunctions\"}",
                   reply))
        return false;
    enabled = reply.find("\"mtp\":true") != std::string::npos;
    return true;
}

}  // namespace

Return<void> UsbGadget::setCurrentUsbFunctions(uint64_t functions,
                                               const sp<IUsbGadgetCallback>& callback,
                                               uint64_t /*timeout*/) {
    Status status;
    if ((functions & ~kAcceptedFunctions) != 0) {
        ALOGW("unsupported function request: 0x%llx",
              static_cast<unsigned long long>(functions));
        status = Status::CONFIGURATION_NOT_SUPPORTED;
    } else {
        const bool want_mtp = (functions & static_cast<uint64_t>(GadgetFunction::MTP)) != 0;
        status = host_set_mtp(want_mtp) ? Status::SUCCESS : Status::ERROR;
        if (status != Status::SUCCESS)
            ALOGE("host broker rejected mtp=%d", want_mtp ? 1 : 0);
    }
    if (callback != nullptr) {
        const auto result = callback->setCurrentUsbFunctionsCb(functions, status);
        if (!result.isOk()) ALOGE("setCurrentUsbFunctionsCb: %s",
                                  result.description().c_str());
    }
    return ::android::hardware::Void();
}

Return<void> UsbGadget::getCurrentUsbFunctions(const sp<IUsbGadgetCallback>& callback) {
    // Boot progress gates on this callback (finishBoot waits for it), so a
    // dead broker degrades to "no functions" rather than blocking boot.
    bool mtp = false;
    if (!host_get_mtp(mtp)) ALOGW("host broker unavailable; reporting no functions");
    const uint64_t functions =
        mtp ? static_cast<uint64_t>(GadgetFunction::MTP)
            : static_cast<uint64_t>(GadgetFunction::NONE);
    if (callback != nullptr) {
        const auto result =
            callback->getCurrentUsbFunctionsCb(functions, Status::FUNCTIONS_APPLIED);
        if (!result.isOk()) ALOGE("getCurrentUsbFunctionsCb: %s",
                                  result.description().c_str());
    }
    return ::android::hardware::Void();
}

}  // namespace vendor::remarkable::usbgadget
