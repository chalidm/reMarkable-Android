// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_protocol.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

std::vector<unsigned char> framebuffer;

} // namespace

extern "C" {

int quill_init() {
    framebuffer.assign(static_cast<std::size_t>(rm::android::kPanelBufferStride) *
                           rm::android::kDisplayHeight,
                       0);
    return 0;
}

int quill_width() { return static_cast<int>(rm::android::kPanelBufferWidth); }
int quill_height() { return static_cast<int>(rm::android::kDisplayHeight); }
int quill_stride() { return static_cast<int>(rm::android::kPanelBufferStride); }
int quill_format() { return 4; }
unsigned char* quill_buffer() { return framebuffer.data(); }

unsigned long quill_swap_color_full(int x, int y, int width, int height) {
    if (x != 0 || y != 0 || width != static_cast<int>(rm::android::kDisplayWidth) ||
        height != static_cast<int>(rm::android::kDisplayHeight))
        return 0;

    std::size_t nonwhite = 0;
    std::size_t colored = 0;
    std::size_t white = 0;
    for (std::uint32_t row = 0; row < rm::android::kDisplayHeight; ++row) {
        for (std::uint32_t column = 0; column < rm::android::kDisplayWidth;
             ++column) {
            const auto offset = static_cast<std::size_t>(row) *
                                    rm::android::kPanelBufferStride +
                                static_cast<std::size_t>(column) * 4U;
            const auto blue = framebuffer[offset];
            const auto green = framebuffer[offset + 1];
            const auto red = framebuffer[offset + 2];
            if (framebuffer[offset + 3] != 0xff) return 0;
            if (blue == 0xff && green == 0xff && red == 0xff)
                ++white;
            else
                ++nonwhite;
            if (blue != green || green != red) ++colored;
        }
    }
    // Prove the supplied artwork, including its CMYK accent colors, reached the
    // full panel rather than an empty or fallback white frame.
    return nonwhite > 25'000 && colored > 5'000 && white > nonwhite ? 1UL : 0UL;
}

void quill_process_events() {}

} // extern "C"
