// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_transport.hpp"

extern "C" {
#include "rm_frame_client.h"
}

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

int main() {
    using namespace rm::android;
    constexpr std::uint32_t direct_stride = kDisplayStride + 48U;
    const auto direct_bytes = static_cast<std::size_t>(direct_stride) * kDisplayHeight;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-android-c-frame-" + std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string server_error;
    if (!server.listen_at(socket, server_error)) {
        std::cerr << server_error << '\n';
        return 1;
    }

    unsigned received = 0;
    std::thread server_thread([&] {
        if (!server.accept_one(server_error)) return;
        if (!server.supports_repaint_ack()) {
            server_error = "Android C client did not negotiate repaint acknowledgements";
            return;
        }
        for (unsigned expected = 0; expected < 3; ++expected) {
            if (!server.receive_one(
                    [&](const Present& present, std::span<const std::byte> pixels,
                        std::string& callback_error) {
                        if (present.sequence != 11 + expected || present.buffer_index != 0 ||
                            pixels.size() != (expected == 2 ? direct_bytes
                                                           : static_cast<std::size_t>(
                                                                 kDisplayStride) *
                                                                 kDisplayHeight) ||
                            pixels.front() != (expected == 0 ? std::byte{0x2a}
                                                : expected == 1 ? std::byte{0x3b}
                                                                : std::byte{0x4c}) ||
                            (expected == 2 &&
                             ((present.flags & present_flag_direct_fd) == 0 ||
                              present.pixel_format != PixelFormat::rgba8888 ||
                              present.row_stride_bytes != direct_stride ||
                              present.acquire_wait_ns != 77))) {
                            callback_error = "Android C client produced an incompatible frame";
                            return false;
                        }
                        // A slow but healthy consume - a complete exact audit
                        // of the 13.4 MiB target is the worst real case - must
                        // still fit inside the present deadline.
                        if (expected == 0)
                            std::this_thread::sleep_for(std::chrono::milliseconds(600));
                        if (expected == 1) server.request_repaint_after_ack();
                        ++received;
                        return true;
                    },
                    server_error)) return;
        }
        server.close_client();
    });

    char error[160] = {0};
    rm_frame_client* client = rm_frame_client_open(socket.c_str(), 0, error, sizeof(error));
    if (client == nullptr) {
        std::cerr << error << '\n';
        server_thread.join();
        return 1;
    }
    if (!rm_frame_client_supports_exact_repair(client)) {
        std::cerr << "Android C client did not negotiate exact repaint semantics\n";
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    size_t bytes = 0;
    auto* buffer = static_cast<std::byte*>(rm_frame_client_buffer(client, 0, &bytes));
    if (buffer == nullptr || bytes != static_cast<std::size_t>(kDisplayStride) * kDisplayHeight) {
        std::cerr << "Android C client returned an invalid shared buffer\n";
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    std::fill(buffer, buffer + bytes, std::byte{0x2a});
    const rm_frame_rect damage{0, 0, 32, 32};
    if (rm_frame_client_present(client, 11, 987654, 0, RM_FRAME_HINT_TEXT,
                                &damage, 1, error, sizeof(error)) != 0) {
        std::cerr << error << '\n';
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    buffer[0] = std::byte{0x3b};
    if (rm_frame_client_present(client, 12, 987655, 0, RM_FRAME_HINT_TEXT,
                                &damage, 1, error, sizeof(error)) !=
        RM_FRAME_PRESENT_REPAINT_REQUESTED) {
        std::cerr << error << '\n';
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    const auto direct_path = std::filesystem::temp_directory_path() /
                             ("rm-android-direct-frame-" + std::to_string(::getpid()));
    const int direct_fd = ::open(direct_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (direct_fd < 0 || ::ftruncate(direct_fd, static_cast<off_t>(direct_bytes)) != 0) {
        std::cerr << "cannot create Android C direct frame\n";
        if (direct_fd >= 0) ::close(direct_fd);
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    auto* direct = static_cast<std::byte*>(
        ::mmap(nullptr, direct_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, direct_fd, 0));
    if (direct == MAP_FAILED) {
        std::cerr << "cannot map Android C direct frame\n";
        ::close(direct_fd);
        ::unlink(direct_path.c_str());
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    std::fill(direct, direct + direct_bytes, std::byte{0x4c});
    if (rm_frame_client_present_direct(client, 13, 987656, direct_fd, direct_stride, 1,
                                       RM_FRAME_HINT_TEXT, &damage, 1, 77,
                                       error, sizeof(error)) != 0) {
        std::cerr << error << '\n';
        ::munmap(direct, direct_bytes);
        ::close(direct_fd);
        ::unlink(direct_path.c_str());
        rm_frame_client_close(client);
        server_thread.join();
        return 1;
    }
    ::munmap(direct, direct_bytes);
    ::close(direct_fd);
    ::unlink(direct_path.c_str());
    server_thread.join();
    if (!server_error.empty()) {
        std::cerr << server_error << '\n';
        rm_frame_client_close(client);
        return 1;
    }
    bool saw_disconnect = false;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (rm_frame_client_is_disconnected(client)) {
            saw_disconnect = true;
            break;
        }
        ::usleep(10'000);
    }
    if (!saw_disconnect) {
        std::cerr << "Android C client health probe missed an idle peer close\n";
        rm_frame_client_close(client);
        return 1;
    }
    rm_frame_client_close(client);
    if (received != 3) {
        std::cerr << "Android C frames were not acknowledged\n";
        return 1;
    }

    // RGB565 is capability-gated, uses a half-sized staging allocation, and
    // accepts a 2-byte-aligned padded direct stride. Exercise the same C source
    // Android links, rather than only the C++ convenience client.
    {
        constexpr std::uint32_t stride565 = kDisplayWidth * 2U;
        constexpr std::uint32_t direct_stride565 = stride565 + 24U;
        const auto bytes565 = static_cast<std::size_t>(stride565) * kDisplayHeight;
        const auto direct_bytes565 =
            static_cast<std::size_t>(direct_stride565) * kDisplayHeight;
        const auto socket565 = (std::filesystem::temp_directory_path() /
            ("rm-android-c-frame-565-" + std::to_string(::getpid()) + ".sock")).string();
        FrameServer server565;
        std::string server565_error;
        if (!server565.listen_at(socket565, server565_error)) {
            std::cerr << server565_error << '\n';
            return 1;
        }
        unsigned received565 = 0;
        std::thread server565_thread([&] {
            if (!server565.accept_one(server565_error)) return;
            for (unsigned expected = 0; expected < 2; ++expected) {
                if (!server565.receive_one(
                        [&](const Present& present, std::span<const std::byte> pixels,
                            std::string& callback_error) {
                            const bool direct_present = expected == 1;
                            if (present.pixel_format != PixelFormat::rgb565 ||
                                present.row_stride_bytes !=
                                    (direct_present ? direct_stride565 : stride565) ||
                                pixels.size() !=
                                    (direct_present ? direct_bytes565 : bytes565) ||
                                pixels.front() !=
                                    (direct_present ? std::byte{0x34} : std::byte{0x12}) ||
                                direct_present !=
                                    ((present.flags & present_flag_direct_fd) != 0)) {
                                callback_error = "RGB565 C client produced an incompatible frame";
                                return false;
                            }
                            ++received565;
                            return true;
                        }, server565_error)) return;
            }
            server565.close_client();
        });

        char error565[160] = {0};
        rm_frame_client* client565 = rm_frame_client_open_format(
            socket565.c_str(), RM_FRAME_PIXEL_FORMAT_RGB565,
            error565, sizeof(error565));
        if (client565 == nullptr || !rm_frame_client_supports_rgb565(client565)) {
            std::cerr << (client565 == nullptr ? error565 :
                          "RGB565 capability was not negotiated") << '\n';
            if (client565 != nullptr) rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        size_t mapped565 = 0;
        auto* buffer565 = static_cast<std::byte*>(
            rm_frame_client_buffer(client565, 0, &mapped565));
        const rm_frame_rect damage565{0, 0, 32, 32};
        if (buffer565 == nullptr || mapped565 != bytes565) {
            std::cerr << "RGB565 staging allocation was not half-sized\n";
            rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        std::fill(buffer565, buffer565 + mapped565, std::byte{0x12});
        if (rm_frame_client_present(client565, 1, 1, 0, RM_FRAME_HINT_COLOR,
                                    &damage565, 1, error565, sizeof(error565)) != 0) {
            std::cerr << error565 << '\n';
            rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        const auto direct565_path = std::filesystem::temp_directory_path() /
            ("rm-android-direct-frame-565-" + std::to_string(::getpid()));
        const int direct565_fd = ::open(direct565_path.c_str(),
            O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        if (direct565_fd < 0 ||
            ::ftruncate(direct565_fd, static_cast<off_t>(direct_bytes565)) != 0) {
            std::cerr << "cannot create RGB565 direct frame\n";
            if (direct565_fd >= 0) ::close(direct565_fd);
            rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        auto* direct565 = static_cast<std::byte*>(::mmap(
            nullptr, direct_bytes565, PROT_READ | PROT_WRITE, MAP_SHARED,
            direct565_fd, 0));
        if (direct565 == MAP_FAILED) {
            std::cerr << "cannot map RGB565 direct frame\n";
            ::close(direct565_fd);
            ::unlink(direct565_path.c_str());
            rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        std::fill(direct565, direct565 + direct_bytes565, std::byte{0x34});
        if (rm_frame_client_present_direct_format(
                client565, 2, 2, direct565_fd, direct_stride565,
                RM_FRAME_PIXEL_FORMAT_RGB565, RM_FRAME_HINT_COLOR,
                &damage565, 1, 0, error565, sizeof(error565)) != 0) {
            std::cerr << error565 << '\n';
            ::munmap(direct565, direct_bytes565);
            ::close(direct565_fd);
            ::unlink(direct565_path.c_str());
            rm_frame_client_close(client565);
            server565_thread.join();
            return 1;
        }
        ::munmap(direct565, direct_bytes565);
        ::close(direct565_fd);
        ::unlink(direct565_path.c_str());
        rm_frame_client_close(client565);
        server565_thread.join();
        if (!server565_error.empty() || received565 != 2) {
            std::cerr << (server565_error.empty() ?
                          "RGB565 frames were not acknowledged" : server565_error) << '\n';
            return 1;
        }
    }

    // A staggered deployment must remain drawable when the host deliberately
    // withholds RGB565. This is the protocol half of HWC's format-3 -> XRGB
    // reconnect: the first open is rejected by capability, while the same
    // server immediately accepts the established 32-bit staging format.
    {
        const auto fallback_socket = (std::filesystem::temp_directory_path() /
            ("rm-android-c-frame-565-fallback-" +
             std::to_string(::getpid()) + ".sock")).string();
        FrameServer fallback_server;
        std::string fallback_server_error;
        if (!fallback_server.listen_at(fallback_socket, fallback_server_error)) {
            std::cerr << fallback_server_error << '\n';
            return 1;
        }
        if (::setenv("RM_FRAME_NO_RGB565", "1", 1) != 0) {
            std::cerr << "cannot enable RGB565 fallback test gate\n";
            return 1;
        }
        bool fallback_frame_received = false;
        std::thread fallback_server_thread([&] {
            if (!fallback_server.accept_one(fallback_server_error)) return;
            fallback_server.close_client();
            if (!fallback_server.accept_one(fallback_server_error)) return;
            static_cast<void>(fallback_server.receive_one(
                [&](const Present& present, std::span<const std::byte> pixels,
                    std::string& callback_error) {
                    if (present.pixel_format != PixelFormat::xrgb8888 ||
                        pixels.size() != static_cast<std::size_t>(kDisplayStride) *
                                             kDisplayHeight ||
                        pixels.front() != std::byte{0x56}) {
                        callback_error = "RGB565 fallback did not use XRGB staging";
                        return false;
                    }
                    fallback_frame_received = true;
                    return true;
                }, fallback_server_error));
        });
        char fallback_error[160] = {0};
        rm_frame_client* refused565 = rm_frame_client_open_format(
            fallback_socket.c_str(), RM_FRAME_PIXEL_FORMAT_RGB565,
            fallback_error, sizeof(fallback_error));
        if (refused565 != nullptr) {
            std::cerr << "RGB565 connected despite a withheld capability\n";
            rm_frame_client_close(refused565);
            fallback_server_thread.join();
            ::unsetenv("RM_FRAME_NO_RGB565");
            return 1;
        }
        rm_frame_client* fallback_client = rm_frame_client_open_format(
            fallback_socket.c_str(), RM_FRAME_PIXEL_FORMAT_XRGB8888,
            fallback_error, sizeof(fallback_error));
        if (fallback_client == nullptr) {
            std::cerr << fallback_error << '\n';
            fallback_server_thread.join();
            ::unsetenv("RM_FRAME_NO_RGB565");
            return 1;
        }
        size_t fallback_bytes = 0;
        auto* fallback_buffer = static_cast<std::byte*>(
            rm_frame_client_buffer(fallback_client, 0, &fallback_bytes));
        const rm_frame_rect fallback_damage{0, 0, 32, 32};
        if (fallback_buffer == nullptr ||
            fallback_bytes != static_cast<std::size_t>(kDisplayStride) *
                                  kDisplayHeight) {
            std::cerr << "RGB565 fallback staging allocation is invalid\n";
            rm_frame_client_close(fallback_client);
            fallback_server_thread.join();
            ::unsetenv("RM_FRAME_NO_RGB565");
            return 1;
        }
        std::fill(fallback_buffer, fallback_buffer + fallback_bytes,
                  std::byte{0x56});
        if (rm_frame_client_present(
                fallback_client, 1, 1, 0, RM_FRAME_HINT_COLOR,
                &fallback_damage, 1, fallback_error,
                sizeof(fallback_error)) != 0) {
            std::cerr << fallback_error << '\n';
            rm_frame_client_close(fallback_client);
            fallback_server_thread.join();
            ::unsetenv("RM_FRAME_NO_RGB565");
            return 1;
        }
        rm_frame_client_close(fallback_client);
        fallback_server_thread.join();
        ::unsetenv("RM_FRAME_NO_RGB565");
        if (!fallback_server_error.empty() || !fallback_frame_received) {
            std::cerr << (fallback_server_error.empty()
                              ? "RGB565 fallback frame was not received"
                              : fallback_server_error)
                      << '\n';
            return 1;
        }
    }

    // A wedged host must not hold SurfaceFlinger inside present indefinitely.
    // The client is expected to give up close to its own deadline; the whole
    // point of the bound is that a dead peer costs one second, not three.
    {
        const auto wedged_socket =
            (std::filesystem::temp_directory_path() /
             ("rm-android-c-wedged-" + std::to_string(::getpid()) + ".sock")).string();
        FrameServer wedged_server;
        std::string wedged_error;
        if (!wedged_server.listen_at(wedged_socket, wedged_error)) {
            std::cerr << wedged_error << '\n';
            return 1;
        }
        std::thread wedged_thread([&] {
            if (!wedged_server.accept_one(wedged_error)) return;
            // Accept the connection and then never read a packet: this is what
            // a host stuck before its acknowledgement looks like from the
            // guest's side.
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            wedged_server.close_client();
        });
        char wedged_client_error[160] = {0};
        rm_frame_client* wedged_client = rm_frame_client_open(
            wedged_socket.c_str(), 0, wedged_client_error, sizeof(wedged_client_error));
        if (wedged_client == nullptr) {
            std::cerr << wedged_client_error << '\n';
            wedged_thread.join();
            return 1;
        }
        size_t wedged_bytes = 0;
        auto* wedged_buffer = static_cast<std::byte*>(
            rm_frame_client_buffer(wedged_client, 0, &wedged_bytes));
        if (wedged_buffer != nullptr && wedged_bytes > 0)
            std::fill(wedged_buffer, wedged_buffer + wedged_bytes, std::byte{0x5d});
        const rm_frame_rect wedged_damage{0, 0, 32, 32};
        const auto wedged_begin = std::chrono::steady_clock::now();
        const int wedged_result = rm_frame_client_present(
            wedged_client, 21, 123456, 0, RM_FRAME_HINT_TEXT, &wedged_damage, 1,
            wedged_client_error, sizeof(wedged_client_error));
        const auto wedged_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - wedged_begin);
        rm_frame_client_close(wedged_client);
        wedged_thread.join();
        std::filesystem::remove(wedged_socket);
        if (wedged_result == 0) {
            std::cerr << "Android C client reported success against a wedged host\n";
            return 1;
        }
        // One deadline for the write plus one for the acknowledgement read is
        // the documented worst case; anything beyond that is a stall
        // SurfaceFlinger would have to absorb.
        if (wedged_elapsed > std::chrono::milliseconds(2100)) {
            std::cerr << "Android C client stayed in present for "
                      << wedged_elapsed.count() << " ms against a wedged host\n";
            return 1;
        }
    }

    std::cout << "Android C frame-client compatibility test passed\n";
    return 0;
}
