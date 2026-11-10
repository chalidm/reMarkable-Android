// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_client.h"
#include "rm_android/frame_protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

namespace {
constexpr std::uint32_t width = rm::android::kDisplayWidth;
constexpr std::uint32_t height = rm::android::kDisplayHeight;
constexpr std::uint32_t stride = width * 4;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
}

int main(int argc, char** argv) {
    const std::string socket = argc > 1 ? argv[1] : "/tmp/rm-frame-test.sock";
    char error[256]{};
    rm_frame_client* client = rm_frame_client_open(socket.c_str(), 0, error, sizeof(error));
    if (client == nullptr) { std::cerr << error << '\n'; return 1; }
    size_t byte_count{};
    auto* pixels = static_cast<std::uint8_t*>(rm_frame_client_buffer(client, 0, &byte_count));
    if (pixels == nullptr || byte_count != static_cast<std::size_t>(stride) * height) {
        std::cerr << "unexpected shared frame size\n"; rm_frame_client_close(client); return 1;
    }
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto offset = static_cast<std::size_t>(y) * stride + x * 4U;
            pixels[offset] = static_cast<std::uint8_t>((x * 255U) / width);
            pixels[offset + 1] = static_cast<std::uint8_t>((y * 255U) / height);
            pixels[offset + 2] = 0x80;
            pixels[offset + 3] = 0xff;
        }
    }
    const rm_frame_rect full{0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
    const int result = rm_frame_client_present(client, 1, now_ns(), 0,
                                                RM_FRAME_HINT_COLOR | RM_FRAME_HINT_FORCE_FULL,
                                                &full, 1, error, sizeof(error));
    if (result != 0) std::cerr << error << '\n';
    const char* outside_delay_text = std::getenv("RM_FRAME_DEMO_OUTSIDE_DELAY_MS");
    const char* inside_delay_text = std::getenv("RM_FRAME_DEMO_INSIDE_DELAY_MS");
    const bool overdeclare_full = [] {
        const char* value = std::getenv("RM_FRAME_DEMO_OVERDECLARE_FULL");
        return value != nullptr && value[0] == '1' && value[1] == '\0';
    }();
    if (outside_delay_text != nullptr && inside_delay_text != nullptr) {
        std::cerr << "only one frame-demo follow-up may be selected\n";
        rm_frame_client_close(client);
        return 2;
    }
    const char* followup_delay_text = inside_delay_text != nullptr
        ? inside_delay_text : outside_delay_text;
    if (result == 0 && followup_delay_text != nullptr) {
        char* end = nullptr;
        const auto followup_delay = std::strtoul(followup_delay_text, &end, 10);
        if (end == followup_delay_text || *end != '\0' || followup_delay > 5000UL) {
            std::cerr << "invalid frame-demo follow-up delay\n";
            rm_frame_client_close(client);
            return 2;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(followup_delay));
        const std::uint32_t followup_y = inside_delay_text != nullptr
            ? (height * 5U) / 9U : 0U;
        const std::uint32_t followup_rows = inside_delay_text != nullptr
            ? height - followup_y : std::min<std::uint32_t>(64U, height);
        std::memset(pixels + static_cast<std::size_t>(stride) * followup_y, 0x20,
                    static_cast<std::size_t>(stride) * followup_rows);
        const rm_frame_rect followup = overdeclare_full
            ? full
            : rm_frame_rect{0, static_cast<std::int32_t>(followup_y),
                            static_cast<std::int32_t>(width),
                            static_cast<std::int32_t>(followup_rows)};
        if (rm_frame_client_present(client, 2, now_ns(), 0, RM_FRAME_HINT_COLOR,
                                    &followup, 1, error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
    }
    rm_frame_client_close(client);
    return result == 0 ? 0 : 1;
}
