// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/display_snapshot.hpp"
#include "rm_android/control_auth.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <limits>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace rm::android {
namespace {

bool read_exact(int fd, void* output, std::size_t bytes) noexcept {
    auto* cursor = static_cast<std::byte*>(output);
    while (bytes != 0) {
        const auto count = ::recv(fd, cursor, bytes, 0);
        if (count > 0) {
            cursor += count;
            bytes -= static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool write_exact(int fd, const void* input, std::size_t bytes) noexcept {
    const auto* cursor = static_cast<const std::byte*>(input);
    while (bytes != 0) {
        const auto count = ::send(fd, cursor, bytes, MSG_NOSIGNAL);
        if (count > 0) {
            cursor += count;
            bytes -= static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

} // namespace

bool make_display_snapshot_rgb565(
    std::span<const std::byte> canonical_frame, PixelFormat canonical_format,
    const DisplaySnapshotRequestWire& request, std::vector<std::byte>& output,
    std::string& error) {
    if (canonical_format != PixelFormat::xrgb8888 &&
        canonical_format != PixelFormat::rgba8888) {
        error = "snapshot canonical format is not 32-bit";
        return false;
    }
    constexpr auto required = static_cast<std::size_t>(kDisplayStride) *
                              kDisplayHeight;
    if (canonical_frame.size() != required) {
        error = "snapshot canonical frame has the wrong size";
        return false;
    }
    const auto right = static_cast<std::int64_t>(request.x) + request.width;
    const auto bottom = static_cast<std::int64_t>(request.y) + request.height;
    if (request.x < 0 || request.y < 0 || request.width <= 0 ||
        request.height <= 0 || right > kDisplayWidth || bottom > kDisplayHeight ||
        request.output_width == 0 || request.output_height == 0 ||
        request.output_width > kDisplayWidth ||
        request.output_height > kDisplayHeight) {
        error = "snapshot geometry is outside the display";
        return false;
    }
    const auto output_pixels = static_cast<std::uint64_t>(request.output_width) *
                               request.output_height;
    if (output_pixels > static_cast<std::uint64_t>(kDisplayWidth) * kDisplayHeight ||
        output_pixels * 2U > std::numeric_limits<std::size_t>::max()) {
        error = "snapshot output is too large";
        return false;
    }

    output.resize(static_cast<std::size_t>(output_pixels * 2U));
    const auto red_index = canonical_format == PixelFormat::rgba8888 ? 0U : 2U;
    const auto blue_index = canonical_format == PixelFormat::rgba8888 ? 2U : 0U;
    for (std::uint32_t out_y = 0; out_y < request.output_height; ++out_y) {
        const auto source_y = static_cast<std::uint32_t>(request.y) +
            static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(out_y) * request.height) /
                request.output_height);
        for (std::uint32_t out_x = 0; out_x < request.output_width; ++out_x) {
            const auto source_x = static_cast<std::uint32_t>(request.x) +
                static_cast<std::uint32_t>(
                    (static_cast<std::uint64_t>(out_x) * request.width) /
                    request.output_width);
            const auto source = static_cast<std::size_t>(source_y) * kDisplayStride +
                                static_cast<std::size_t>(source_x) * kBytesPerPixel;
            const auto packed = pack_rgb565(
                std::to_integer<std::uint8_t>(canonical_frame[source + red_index]),
                std::to_integer<std::uint8_t>(canonical_frame[source + 1U]),
                std::to_integer<std::uint8_t>(canonical_frame[source + blue_index]));
            const auto destination =
                (static_cast<std::size_t>(out_y) * request.output_width + out_x) * 2U;
            std::memcpy(output.data() + destination, &packed, sizeof(packed));
        }
    }
    return true;
}

DisplaySnapshotServer::~DisplaySnapshotServer() {
    stop();
}

bool DisplaySnapshotServer::start(const std::string& path, unsigned socket_gid,
                                  Provider provider, std::string& error) {
    if (running_) {
        error = "snapshot server is already running";
        return false;
    }
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "snapshot socket path is invalid";
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        error = std::string("snapshot socket: ") + std::strerror(errno);
        return false;
    }
    ::unlink(path.c_str());
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    const bool bound = ::bind(fd, reinterpret_cast<const sockaddr*>(&address),
                              sizeof(address)) == 0;
    const bool owned = !bound || ::geteuid() != 0 ||
        ::chown(path.c_str(), 0, static_cast<gid_t>(socket_gid)) == 0;
    if (!bound || !owned || ::chmod(path.c_str(), 0660) < 0 || ::listen(fd, 2) < 0) {
        error = std::string("snapshot socket setup: ") + std::strerror(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return false;
    }
    path_ = path;
    provider_ = std::move(provider);
    listen_fd_ = fd;
    running_ = true;
    worker_ = std::thread([this] { run(); });
    return true;
}

void DisplaySnapshotServer::stop() noexcept {
    if (!running_.exchange(false)) return;
    const int fd = listen_fd_.exchange(-1);
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
    }
    if (worker_.joinable()) worker_.join();
    if (!path_.empty()) ::unlink(path_.c_str());
}

void DisplaySnapshotServer::run() noexcept {
    while (running_) {
        const int fd = listen_fd_.load();
        if (fd < 0) break;
        pollfd ready{fd, POLLIN, 0};
        const int polled = ::poll(&ready, 1, 250);
        if (polled < 0 && errno == EINTR) continue;
        if (polled <= 0 || (ready.revents & POLLIN) == 0) continue;
        const int client = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (running_) std::cerr << "snapshot accept: " << std::strerror(errno) << '\n';
            continue;
        }
        LocalPeerIdentity identity;
        constexpr std::array required{kHostControlGroup, kHostInkGroup};
        if (!read_local_peer_identity(client, identity) || identity.uid == 1000 ||
            !authorize_local_peer(identity, required)) {
            ::close(client);
            continue;
        }
        timeval timeout{1, 0};
        static_cast<void>(::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                                      &timeout, sizeof(timeout)));
        static_cast<void>(::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                                      &timeout, sizeof(timeout)));
        serve(client);
        ::close(client);
    }
}

void DisplaySnapshotServer::serve(int client) noexcept {
    DisplaySnapshotRequestWire request{};
    if (!read_exact(client, &request, sizeof(request))) return;
    DisplaySnapshotResponseWire response{
        kDisplaySnapshotMagic, kDisplaySnapshotVersion,
        static_cast<std::uint16_t>(sizeof(DisplaySnapshotResponseWire)), -1,
        static_cast<std::uint32_t>(PixelFormat::rgb565), 0, 0, 0, 0};
    std::vector<std::byte> pixels;
    std::string error;
    if (request.magic != kDisplaySnapshotMagic ||
        request.version != kDisplaySnapshotVersion ||
        request.size != sizeof(DisplaySnapshotRequestWire)) {
        response.status = -2;
    } else if (provider_ && provider_(request, pixels, error)) {
        response.status = 0;
        response.width = request.output_width;
        response.height = request.output_height;
        response.row_stride_bytes = request.output_width * 2U;
        response.payload_bytes = static_cast<std::uint32_t>(pixels.size());
    } else {
        response.status = -3;
        if (!error.empty()) std::cerr << "snapshot rejected: " << error << '\n';
    }
    if (!write_exact(client, &response, sizeof(response)) ||
        response.status != 0) return;
    static_cast<void>(write_exact(client, pixels.data(), pixels.size()));
}

} // namespace rm::android
