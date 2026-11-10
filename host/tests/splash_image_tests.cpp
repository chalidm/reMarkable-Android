// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/splash_image.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

bool pixel_is_white(const std::vector<unsigned char>& frame, int stride,
                    int x, int y) {
    const auto offset = static_cast<std::size_t>(y) * stride +
                        static_cast<std::size_t>(x) * 4U;
    return frame[offset] == 0xff && frame[offset + 1] == 0xff &&
           frame[offset + 2] == 0xff && frame[offset + 3] == 0xff;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: rm-splash-image-tests ARTWORK.jpg\n";
        return 2;
    }

    constexpr int logical_width = 954;
    constexpr int buffer_width = 960;
    constexpr int height = 1696;
    constexpr int stride = buffer_width * 4;
    constexpr unsigned char guard = 0x5a;
    std::vector<unsigned char> frame(
        static_cast<std::size_t>(stride) * height, guard);
    std::string error;
    check(rm::android::render_splash_bgra(
              argv[1], frame.data(), stride, logical_width, height, error),
          "shared 3:4 artwork fits the Paper Pro Move panel");
    check(error.empty(), "successful Move rendering reports no error");

    // 1086x1448 (3:4) fits 954 pixels wide at 1272 pixels high, leaving 212
    // white rows above and below. The logical/padded-width boundary must stay
    // untouched because the final six columns are not physical panel pixels.
    check(pixel_is_white(frame, stride, 0, 0) &&
              pixel_is_white(frame, stride, logical_width - 1, 211) &&
              pixel_is_white(frame, stride, 0, height - 1),
          "Move splash letterbox is initialized to opaque white");
    bool padding_untouched = true;
    bool has_nonwhite = false;
    bool has_color = false;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < logical_width; ++x) {
            const auto offset = static_cast<std::size_t>(y) * stride +
                                static_cast<std::size_t>(x) * 4U;
            const auto blue = frame[offset];
            const auto green = frame[offset + 1];
            const auto red = frame[offset + 2];
            has_nonwhite |= blue != 0xff || green != 0xff || red != 0xff;
            has_color |= blue != green || green != red;
            if (frame[offset + 3] != 0xff) padding_untouched = false;
        }
        for (int x = logical_width; x < buffer_width; ++x) {
            const auto offset = static_cast<std::size_t>(y) * stride +
                                static_cast<std::size_t>(x) * 4U;
            for (int channel = 0; channel < 4; ++channel)
                padding_untouched &= frame[offset + channel] == guard;
        }
    }
    check(has_nonwhite && has_color,
          "Move splash contains the reviewed artwork rather than only padding");
    check(padding_untouched,
          "Move splash does not write Quill alignment-only columns");

    std::vector<unsigned char> invalid(64, guard);
    error.clear();
    check(!rm::android::render_splash_bgra(
              argv[1], invalid.data(), 8, 3, 2, error) && !error.empty(),
          "an undersized destination stride is rejected");

    if (failures == 0) std::cout << "All splash image tests passed\n";
    return failures == 0 ? 0 : 1;
}
