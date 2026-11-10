// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_client.h"
#include "rm_android/frame_protocol.hpp"

#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

namespace {
constexpr std::uint32_t kWidth = rm::android::kDisplayWidth;
constexpr std::uint32_t kHeight = rm::android::kDisplayHeight;
constexpr std::uint32_t kStride = kWidth * 4U;
constexpr std::uint32_t kContentTop = rm::android::kStatusBarHeight;
constexpr std::uint32_t kContentBottom =
    kHeight - rm::android::kNavigationBarHeight;
constexpr std::uint32_t kContentRows = kContentBottom - kContentTop;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
}

int main(int argc, char** argv) {
    if (argc != 2 && argc != 4 && argc != 6 && argc != 8) return 2;
    const char* cold_value = std::getenv("RM_LAUNCH_TEST_COLD");
    const bool cold_stages = cold_value != nullptr && cold_value[0] == '1';
    const char* exact_tail_value = std::getenv("RM_LAUNCH_TEST_EXACT_TAIL");
    const bool exact_tail = exact_tail_value != nullptr && exact_tail_value[0] == '1';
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
    std::memset(pixels, 0xff, byte_count);
    const rm_frame_rect full{0, 0, static_cast<std::int32_t>(kWidth),
                             static_cast<std::int32_t>(kHeight)};
    const char* gpu_full_idle_value = std::getenv("RM_LAUNCH_TEST_GPU_FULL_IDLE");
    if (gpu_full_idle_value != nullptr && gpu_full_idle_value[0] == '1') {
        // Model the two sources of visually idle composer traffic seen on the
        // tablet: whole-buffer alpha/X churn and a tiny neutral SystemUI clock
        // update. The clock must be presented from exact bounded damage; the
        // final material RGB change must still take the complete clean path.
        std::memset(pixels, 0x40, byte_count);
        if (rm_frame_client_present(client, 1, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        for (std::size_t offset = 3; offset < byte_count; offset += 4)
            pixels[offset] = 0x80;
        if (rm_frame_client_present(client, 2, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        for (std::uint32_t y = 100; y < 108; ++y)
            for (std::uint32_t x = 100; x < 108; ++x)
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                    pixels[static_cast<std::size_t>(y) * kStride + x * 4U +
                           channel] = 0x70;
        if (rm_frame_client_present(client, 3, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        for (std::uint32_t y = 300; y < 320; ++y)
            for (std::uint32_t x = 300; x < 320; ++x)
                pixels[static_cast<std::size_t>(y) * kStride + x * 4U] = 0x90;
        if (rm_frame_client_present(client, 4, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        rm_frame_client_close(client);
        return 0;
    }
    const char* gpu_full_burst_value = std::getenv("RM_LAUNCH_TEST_GPU_FULL_BURST");
    const char* idle_clock_value = std::getenv("RM_LAUNCH_TEST_IDLE_CLOCK");
    if (idle_clock_value != nullptr && idle_clock_value[0] == '1') {
        // The frame ACK releases the producer buffer before panel completion.
        // Wait for the actual idle precondition this regression exercises;
        // a fixed delay races the simulator's full-frame file writes.
        const char* metrics_path = std::getenv("RM_LAUNCH_TEST_PANEL_METRICS");
        const auto wait_panel_idle = [&](std::uint64_t sequence) {
            if (metrics_path == nullptr) return false;
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(8);
            while (std::chrono::steady_clock::now() < deadline) {
                std::ifstream input(metrics_path);
                const std::string document{std::istreambuf_iterator<char>(input),
                                           std::istreambuf_iterator<char>()};
                const auto start = document.find("\"panelQueue\":{");
                if (start != std::string::npos) {
                    const auto panel = document.substr(start);
                    if (panel.find("\"executing\":0,\"pending\":0,\"failed\":0") !=
                            std::string::npos &&
                        panel.find("\"completedSequence\":" +
                                   std::to_string(sequence) + ",") != std::string::npos)
                        return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::cerr << "idle clock panel did not complete sequence " << sequence << '\n';
            return false;
        };
        // A coloured Home/SystemUI scene followed by the three classes needed
        // for the idle-drift regression: a tile-rounded status-clock tick, a
        // small idle launcher clock change, and an equally small interactive
        // control change. Only the first two belong on the colour-preserving
        // UI waveform; the interactive update must retain Content.
        for (std::size_t offset = 0; offset < byte_count; offset += 4U) {
            pixels[offset] = 0x20;
            pixels[offset + 1U] = 0x60;
            pixels[offset + 2U] = 0xa0;
            pixels[offset + 3U] = 0xff;
        }
        if (rm_frame_client_present(client, 1, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) < 0) {
            std::cerr << "idle clock initial: " << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        if (!wait_panel_idle(1)) { rm_frame_client_close(client); return 1; }

        const rm_frame_rect status_clock{32, 0, 64, 52};
        for (std::uint32_t y = 44; y < 52; ++y)
            for (std::uint32_t x = 40; x < 48; ++x) {
                const auto pixel = static_cast<std::size_t>(y) * kStride + x * 4U;
                pixels[pixel] = pixels[pixel + 1U] = pixels[pixel + 2U] = 0;
            }
        const int status_clock_result = rm_frame_client_present(
            client, 2, now_ns(), 0, RM_FRAME_HINT_COLOR, &status_clock, 1,
            error, sizeof(error));
        if (status_clock_result < 0) {
            std::cerr << "idle clock status result=" << status_clock_result
                      << ": " << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        if (!wait_panel_idle(2)) { rm_frame_client_close(client); return 1; }

        const rm_frame_rect launcher_clock{96, 96, 32, 32};
        for (std::uint32_t y = 104; y < 112; ++y)
            for (std::uint32_t x = 104; x < 112; ++x) {
                const auto pixel = static_cast<std::size_t>(y) * kStride + x * 4U;
                pixels[pixel] = pixels[pixel + 1U] = pixels[pixel + 2U] = 0xff;
            }
        if (rm_frame_client_present(client, 3, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &launcher_clock, 1,
                                    error, sizeof(error)) < 0) {
            std::cerr << "idle clock launcher: " << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        if (!wait_panel_idle(3)) { rm_frame_client_close(client); return 1; }

        const rm_frame_rect interactive_control{192, 192, 32, 32};
        for (std::uint32_t y = 200; y < 208; ++y)
            for (std::uint32_t x = 200; x < 208; ++x) {
                const auto pixel = static_cast<std::size_t>(y) * kStride + x * 4U;
                pixels[pixel] = 0xe0;
            }
        if (rm_frame_client_present(
                client, 4, now_ns(), 0,
                RM_FRAME_HINT_COLOR | RM_FRAME_HINT_INTERACTIVE,
                &interactive_control, 1, error, sizeof(error)) < 0) {
            std::cerr << "idle clock interactive: " << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        rm_frame_client_close(client);
        return 0;
    }
    if (gpu_full_burst_value != nullptr && gpu_full_burst_value[0] == '1') {
        // Model the complete SurfaceFlinger transactions produced while an
        // application constructs its first scene. Every buffer is genuinely
        // different, but only the last one should reach Color #6's panel path.
        for (std::uint64_t sequence = 1; sequence <= 5; ++sequence) {
            std::memset(pixels, static_cast<int>(0x20U * sequence), byte_count);
            if (rm_frame_client_present(client, sequence, now_ns(), 0,
                                        RM_FRAME_HINT_COLOR, &full, 1,
                                        error, sizeof(error)) != 0) {
                std::cerr << error << '\n';
                rm_frame_client_close(client);
                return 1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        // Let the content-driven quiet deadline publish sequence 5, then send
        // the exact same complete pixels with non-empty producer damage. The
        // host equality gate must turn that sticky-damage present into a no-op.
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        if (rm_frame_client_present(client, 6, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &full, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        rm_frame_client_close(client);
        return 0;
    }
    // Leave one row between the producer's content and strip declarations.
    // Normalization therefore preserves the strip rectangles, while 32-pixel
    // TileDiffer rounding still marks every tile as scanned and can report an
    // apparently exact canonical from this one retained-layer buffer.
    const rm_frame_rect retained_damage[] = {
        {0, 0, static_cast<std::int32_t>(kWidth),
         static_cast<std::int32_t>(kContentTop - 1U)},
        {0, static_cast<std::int32_t>(kContentTop),
         static_cast<std::int32_t>(kWidth),
         static_cast<std::int32_t>(kContentRows)},
        {0, static_cast<std::int32_t>(kContentBottom + 1U),
         static_cast<std::int32_t>(kWidth),
         static_cast<std::int32_t>(kHeight - kContentBottom - 1U)},
    };
    std::uint64_t first_sequence = 1;
    if (argc >= 4) {
        // Prime TileDiffer with a producer-declared exact frame, then keep the
        // same HWC connection alive across the foreground edge. This models
        // the retained-layer failure: an ordinary full-width app buffer can
        // make the host canonical look exact without proving that the system
        // bars were composed into it. The launch cleanup must still ask HWC
        // for a new semantic exact frame.
        if (rm_frame_client_present(client, 100, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR |
                                        RM_FRAME_HINT_EXACT_REPAIR,
                                    &full, 1, error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        std::ofstream ready(argv[2]);
        ready << "ready\n";
        ready.close();
        const auto release_deadline = std::chrono::steady_clock::now() +
                                      std::chrono::seconds(3);
        while (!std::filesystem::exists(argv[3]) &&
               std::chrono::steady_clock::now() < release_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!std::filesystem::exists(argv[3])) {
            std::cerr << "foreground activity test was not released\n";
            rm_frame_client_close(client);
            return 1;
        }
        first_sequence = 101;
    }
    // A small skeleton-like update followed by a genuine quiet interval must
    // not trigger a full refresh. Mark it semantically exact so an independent
    // retained-layer audit cannot be mistaken for the activity cleanup this
    // regression measures.
    constexpr std::size_t skeleton_top = 128U;
    constexpr std::size_t skeleton_rows = 64U;
    std::memset(pixels + skeleton_top * kStride, 0x10,
                skeleton_rows * kStride);
    if (rm_frame_client_present(client, first_sequence, now_ns(), 0,
                                RM_FRAME_HINT_COLOR | RM_FRAME_HINT_EXACT_REPAIR,
                                retained_damage, 3,
                                error, sizeof(error)) != 0) {
        std::cerr << error << '\n';
        rm_frame_client_close(client);
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    if (argc >= 6) {
        std::ofstream skeleton_ready(argv[4]);
        skeleton_ready << "ready\n";
        skeleton_ready.close();
        const auto skeleton_release_deadline = std::chrono::steady_clock::now() +
                                               std::chrono::seconds(3);
        while (!std::filesystem::exists(argv[5]) &&
               std::chrono::steady_clock::now() < skeleton_release_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!std::filesystem::exists(argv[5])) {
            std::cerr << "foreground skeleton test was not released\n";
            rm_frame_client_close(client);
            return 1;
        }
    }

    std::uint64_t exact_sequence = first_sequence + 6U;
    if (cold_stages) {
        std::memset(pixels + static_cast<std::size_t>(kContentTop) * kStride,
                    0x30, static_cast<std::size_t>(kContentRows) * kStride);
        if (rm_frame_client_present(client, first_sequence + 1U, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, retained_damage, 3,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        // A cold process's first ready-looking full library surface is still
        // provisional. Hold beyond displayd's quiet gate so the smoke test can
        // prove it did not request the terminal full composition yet.
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        if (argc == 8) {
            std::ofstream first_stage_ready(argv[6]);
            first_stage_ready << "ready\n";
            first_stage_ready.close();
            const auto first_stage_deadline = std::chrono::steady_clock::now() +
                                              std::chrono::seconds(3);
            while (!std::filesystem::exists(argv[7]) &&
                   std::chrono::steady_clock::now() < first_stage_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!std::filesystem::exists(argv[7])) {
                std::cerr << "cold first-stage test was not released\n";
                rm_frame_client_close(client);
                return 1;
            }
        }
        std::memset(pixels + static_cast<std::size_t>(kContentTop) * kStride,
                    0x60, static_cast<std::size_t>(kContentRows) * kStride);
        if (rm_frame_client_present(client, first_sequence + 2U, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, retained_damage, 3,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        // Some cold readers attach their terminal renderer only after both
        // the shell and loaded-content surfaces looked complete. This third
        // large transaction is the frame the final clean must follow.
        std::memset(pixels + static_cast<std::size_t>(kContentTop) * kStride,
                    0x90, static_cast<std::size_t>(kContentRows) * kStride);
        if (rm_frame_client_present(client, first_sequence + 3U, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, retained_damage, 3,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        exact_sequence = first_sequence + 4U;
    } else {
        for (std::uint64_t offset = 0; offset < 5; ++offset) {
            const auto sequence = first_sequence + 1U + offset;
            // Change a content-sized band on each pass. Together the waves
            // build real canonical activity while their spacing stays inside
            // the trailing stability debounce.
            const auto top = static_cast<std::size_t>(offset * 360U) * kStride;
            const auto rows = static_cast<std::size_t>(360U) * kStride;
            std::memset(pixels + top, static_cast<int>(0x20U * (offset + 1U)), rows);
            if (rm_frame_client_present(client, sequence, now_ns(), 0,
                                        RM_FRAME_HINT_COLOR, retained_damage, 3,
                                        error, sizeof(error)) != 0) {
                std::cerr << error << '\n';
                rm_frame_client_close(client);
                return 1;
            }
            if (offset != 4)
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    // displayd must not replay a retained-strip canonical image through the
    // whole-panel launch clean. Model HWC's response to the host push: wait for
    // one exact-composition request, then send a frame explicitly verified to
    // contain every SurfaceFlinger layer, including both system bars.
    const auto repair_deadline = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(3);
    bool repaired = false;
    while (std::chrono::steady_clock::now() < repair_deadline) {
        if (rm_frame_client_take_exact_repaint(client) != 0 ||
            rm_frame_client_poll_exact_repaint(client) != 0) {
            if (rm_frame_client_present(client, exact_sequence, now_ns(), 0,
                                        RM_FRAME_HINT_COLOR |
                                            RM_FRAME_HINT_EXACT_REPAIR,
                                        &full, 1, error, sizeof(error)) != 0) {
                std::cerr << error << '\n';
                rm_frame_client_close(client);
                return 1;
            }
            repaired = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!repaired) {
        std::cerr << "displayd did not request an exact foreground composition\n";
        rm_frame_client_close(client);
        return 1;
    }
    if (exact_tail) {
        // CPU composition can finish the requested exact scene while smaller
        // renderer transactions are still queued. Model that ordering: a real
        // bounded delta arrives after the exact response. The first exact must
        // not already have flashed, and displayd must ask for a final complete
        // scene before releasing the one terminal clean.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const rm_frame_rect tail_damage{128, 512, 96, 96};
        for (std::int32_t y = tail_damage.y;
             y < tail_damage.y + tail_damage.height; ++y) {
            std::memset(pixels + static_cast<std::size_t>(y) * kStride +
                            static_cast<std::size_t>(tail_damage.x) * 4U,
                        0x55, static_cast<std::size_t>(tail_damage.width) * 4U);
        }
        if (rm_frame_client_present(client, exact_sequence + 1U, now_ns(), 0,
                                    RM_FRAME_HINT_COLOR, &tail_damage, 1,
                                    error, sizeof(error)) != 0) {
            std::cerr << error << '\n';
            rm_frame_client_close(client);
            return 1;
        }
        const auto final_deadline = std::chrono::steady_clock::now() +
                                    std::chrono::seconds(3);
        bool final_repaired = false;
        while (std::chrono::steady_clock::now() < final_deadline) {
            if (rm_frame_client_take_exact_repaint(client) != 0 ||
                rm_frame_client_poll_exact_repaint(client) != 0) {
                if (rm_frame_client_present(client, exact_sequence + 2U,
                                            now_ns(), 0,
                                            RM_FRAME_HINT_COLOR |
                                                RM_FRAME_HINT_EXACT_REPAIR,
                                            &full, 1, error,
                                            sizeof(error)) != 0) {
                    std::cerr << error << '\n';
                    rm_frame_client_close(client);
                    return 1;
                }
                final_repaired = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!final_repaired) {
            std::cerr << "displayd did not revalidate the late composition tail\n";
            rm_frame_client_close(client);
            return 1;
        }
    }
    rm_frame_client_close(client);
    return 0;
}
