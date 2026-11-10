// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Chalid Raqami
#include "Power.h"

#include <log/log.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace aidl::android::hardware::power::ferrari {
namespace {

constexpr char kControlSocket[] = "/dev/remarkable/control.sock";

bool send_request(const std::string& request) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    // Power callbacks can sit on launch and frame-production paths. The host
    // Unix socket normally answers in well under a millisecond; fail open
    // after 50 ms so a busy/unavailable host daemon can never create a visible
    // 300 ms input stall in Android.
    const timeval timeout{0, 50000};
    static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, kControlSocket, sizeof(address.sun_path) - 1);
    bool accepted = false;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
        ::write(fd, request.data(), request.size()) == static_cast<ssize_t>(request.size())) {
        char reply[512];
        const auto count = ::read(fd, reply, sizeof(reply) - 1);
        if (count > 0) {
            reply[count] = '\0';
            accepted = std::strstr(reply, "\"result\"") != nullptr;
        }
    }
    ::close(fd);
    return accepted;
}

const char* mode_name(Mode type) {
    switch (type) {
    case Mode::LOW_POWER: return "low_power";
    case Mode::LAUNCH: return "launch";
    case Mode::EXPENSIVE_RENDERING: return "expensive_rendering";
    case Mode::INTERACTIVE: return "interactive";
    default: return nullptr;
    }
}

bool supported_mode(Mode type) { return mode_name(type) != nullptr; }

bool supported_boost(Boost type) {
    return type == Boost::INTERACTION || type == Boost::DISPLAY_UPDATE_IMMINENT;
}

} // namespace

ndk::ScopedAStatus Power::setMode(Mode type, bool enabled) {
    const char* name = mode_name(type);
    if (name == nullptr) return ndk::ScopedAStatus::ok();
    char request[256];
    const int length = std::snprintf(
        request, sizeof(request),
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"power.setMode\","
        "\"params\":{\"mode\":\"%s\",\"enabled\":%d}}\n",
        name, enabled ? 1 : 0);
    if (length <= 0 || !send_request(std::string(request, static_cast<std::size_t>(length))))
        ALOGW("power: host rejected mode %s=%d", name, enabled);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Power::isModeSupported(Mode type, bool* supported) {
    *supported = supported_mode(type);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Power::setBoost(Boost type, int32_t duration_ms) {
    if (!supported_boost(type)) return ndk::ScopedAStatus::ok();
    const int default_duration = type == Boost::DISPLAY_UPDATE_IMMINENT ? 350 : 250;
    const int duration = std::clamp(duration_ms > 0 ? duration_ms : default_duration, 1, 1500);
    char request[256];
    const int length = std::snprintf(
        request, sizeof(request),
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"power.boost\","
        "\"params\":{\"durationMs\":%d}}\n", duration);
    if (length <= 0 || !send_request(std::string(request, static_cast<std::size_t>(length))))
        ALOGW("power: host rejected boost %d for %d ms", static_cast<int>(type), duration);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Power::isBoostSupported(Boost type, bool* supported) {
    *supported = supported_boost(type);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Power::createHintSession(
    int32_t, int32_t, const std::vector<int32_t>&, int64_t,
    std::shared_ptr<IPowerHintSession>* session) {
    *session = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Power::getHintSessionPreferredRate(int64_t* nanoseconds) {
    *nanoseconds = -1;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

} // namespace aidl::android::hardware::power::ferrari
