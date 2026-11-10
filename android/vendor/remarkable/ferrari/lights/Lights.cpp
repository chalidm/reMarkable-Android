// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
// Frontlight HAL for the Paper Pro. Android never opens the panel or the
// backlight sysfs directly; every brightness change becomes a brightness.set
// JSON-RPC on the host control socket, the same boundary the companion app
// uses (docs/BRIGHTNESS.md). The host clamps into the panel's real range.

#include <aidl/android/hardware/light/BnLights.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using aidl::android::hardware::light::BnLights;
using aidl::android::hardware::light::HwLight;
using aidl::android::hardware::light::HwLightState;
using aidl::android::hardware::light::LightType;
using ndk::ScopedAStatus;

constexpr char kControlSocket[] = "/dev/remarkable/control.sock";
constexpr int kBacklightId = 0;
// The AW99703 frontlight range owned by the host.
constexpr int kHostMaximum = 2047;

bool send_brightness(int level_255) {
    const long host_value = (static_cast<long>(level_255) * kHostMaximum + 127) / 255;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, kControlSocket, sizeof(address.sun_path) - 1);
    bool ok = false;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        char request[160];
        const int length = std::snprintf(request, sizeof(request),
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"brightness.set\","
            "\"params\":{\"value\":%ld}}\n", host_value);
        if (length > 0 && ::write(fd, request, static_cast<size_t>(length)) == length) {
            char reply[512];
            const auto count = ::read(fd, reply, sizeof(reply) - 1);
            if (count > 0) {
                reply[count] = '\0';
                ok = std::strstr(reply, "\"result\"") != nullptr;
            }
        }
    }
    ::close(fd);
    return ok;
}

class Lights : public BnLights {
public:
    ScopedAStatus setLightState(int32_t id, const HwLightState& state) override {
        if (id != kBacklightId)
            return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        // LightsService packs backlight brightness into a grayscale ARGB
        // color; any channel carries the 0..255 level.
        const int level = static_cast<int>(static_cast<uint32_t>(state.color) & 0xFFu);
        if (!send_brightness(level)) {
            ALOGW("frontlight: host brightness.set(%d) failed", level);
            return ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus getLights(std::vector<HwLight>* lights) override {
        HwLight backlight;
        backlight.id = kBacklightId;
        backlight.ordinal = 0;
        backlight.type = LightType::BACKLIGHT;
        lights->clear();
        lights->push_back(backlight);
        return ScopedAStatus::ok();
    }
};
}

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto lights = ndk::SharedRefBase::make<Lights>();
    const std::string instance = std::string(Lights::descriptor) + "/default";
    const binder_status_t status =
        AServiceManager_addService(lights->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("frontlight: cannot register %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;
}
