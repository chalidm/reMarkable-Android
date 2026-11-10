// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_client.h"
#include "rm_android/frame_protocol.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

namespace {
constexpr std::uint32_t kWidth = rm::android::kDisplayWidth;
constexpr std::uint32_t kHeight = rm::android::kDisplayHeight;
constexpr std::uint32_t kStride = kWidth * 4U;
constexpr std::uint32_t kContentTop = rm::android::kStatusBarHeight;
constexpr std::uint32_t kContentRows =
    kHeight - rm::android::kStatusBarHeight -
    rm::android::kNavigationBarHeight;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool checkpoint(const char* ready_path, const char* release_path,
                const char* failure) {
    std::ofstream ready(ready_path);
    ready << "ready\n";
    ready.close();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(3);
    while (!std::filesystem::exists(release_path) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (std::filesystem::exists(release_path)) return true;
    std::cerr << failure << '\n';
    return false;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 6) return 2;
    char error[256]{};
    rm_frame_client* client = rm_frame_client_open(argv[1], 0, error, sizeof(error));
    if (client == nullptr) {
        std::cerr << error << '\n';
        return 1;
    }
    std::size_t byte_count = 0;
    auto* pixels = static_cast<std::uint8_t*>(
        rm_frame_client_buffer(client, 0, &byte_count));
    if (pixels == nullptr || byte_count != static_cast<std::size_t>(kStride) * kHeight) {
        rm_frame_client_close(client);
        return 1;
    }
    const rm_frame_rect full{0, 0, static_cast<std::int32_t>(kWidth),
                             static_cast<std::int32_t>(kHeight)};
    const rm_frame_rect content{0, static_cast<std::int32_t>(kContentTop),
                                static_cast<std::int32_t>(kWidth),
                                static_cast<std::int32_t>(kContentRows)};
    std::memset(pixels, 0xff, byte_count);
    if (rm_frame_client_present(client, 100, now_ns(), 0,
                                RM_FRAME_HINT_COLOR | RM_FRAME_HINT_EXACT_REPAIR,
                                &full, 1, error, sizeof(error)) < 0) {
        std::cerr << error << '\n';
        rm_frame_client_close(client);
        return 1;
    }
    if (!checkpoint(argv[2], argv[3], "scroll test did not receive drag release")) {
        rm_frame_client_close(client);
        return 1;
    }

    for (std::size_t y = kContentTop; y < kContentTop + kContentRows; ++y) {
        for (std::size_t x = 0; x < kWidth; ++x) {
            auto* pixel = pixels + y * kStride + x * 4U;
            pixel[0] = 0x10;
            pixel[1] = 0x40;
            pixel[2] = 0x90;
            pixel[3] = 0xff;
        }
    }
    const int fast_status = rm_frame_client_present(
        client, 101, now_ns(), 0, RM_FRAME_HINT_COLOR,
        &content, 1, error, sizeof(error));
    if (fast_status < 0) {
        std::cerr << error << '\n';
        rm_frame_client_close(client);
        return 1;
    }
    if (!checkpoint(argv[4], argv[5], "scroll test did not receive lift release")) {
        rm_frame_client_close(client);
        return 1;
    }

    const auto exact_deadline = std::chrono::steady_clock::now() +
                                std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < exact_deadline) {
        if (fast_status == RM_FRAME_PRESENT_REPAINT_REQUESTED ||
            rm_frame_client_take_exact_repaint(client) != 0 ||
            rm_frame_client_poll_exact_repaint(client) != 0) {
            if (rm_frame_client_present(client, 102, now_ns(), 0,
                                        RM_FRAME_HINT_COLOR |
                                            RM_FRAME_HINT_EXACT_REPAIR,
                                        &full, 1, error, sizeof(error)) < 0) {
                std::cerr << error << '\n';
                rm_frame_client_close(client);
                return 1;
            }
            rm_frame_client_close(client);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::cerr << "scroll did not request its exact terminal frame\n";
    rm_frame_client_close(client);
    return 1;
}
