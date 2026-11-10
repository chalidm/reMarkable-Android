// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_protocol.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace {
std::vector<unsigned char> framebuffer;
}
extern "C" {
int quill_init() {
    framebuffer.resize(static_cast<std::size_t>(rm::android::kPanelBufferStride) *
                       rm::android::kDisplayHeight);
    return 0;
}
int quill_width() { return rm::android::kPanelBufferWidth; }
int quill_height() { return rm::android::kDisplayHeight; }
int quill_stride() { return rm::android::kPanelBufferStride; }
int quill_format() { return 4; }
unsigned char* quill_buffer() { return framebuffer.data(); }
unsigned long quill_swap_color_full(int, int, int, int) { return 1; }
unsigned long quill_swap_color(int, int, int, int) { return 1; }
unsigned long quill_swap_mono_fast(int, int, int, int) { return 1; }
unsigned long quill_swap_mono_quality(int, int, int, int) { return 1; }
unsigned long quill_swap_ex(int, int, int, int, int, int, int) { return 1; }
void quill_process_events() {}
int quill_wait_idle() {
    const auto* configured = std::getenv("RM_STARTUP_TEST_DIR");
    if (!configured) return -1;
    const auto root = std::filesystem::path(configured);
    if (!std::filesystem::remove(root / "hold")) return 0;
    std::ofstream(root / "blocked") << "waiting for physical completion\n";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!std::filesystem::exists(root / "release")) {
        if (std::chrono::steady_clock::now() >= deadline) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return std::filesystem::exists(root / "fail") ? -1 : 0;
}
}
