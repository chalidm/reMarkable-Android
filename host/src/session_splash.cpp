// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_protocol.hpp"
#include "rm_android/splash_image.hpp"

#include <chrono>
#include <cstdint>
#include <dlfcn.h>
#include <iostream>
#include <string>
#include <thread>

// One-shot session handoff acknowledgement. This process is only launched in
// sessiond's verified ownerless window: it opens the same Quill C ABI as
// displayd, paints one retained frame, submits one full refresh, and exits.
// The vendor singleton has no shutdown API; process exit is the teardown.

namespace {

struct Options {
    std::string quill_library{"/usr/lib/libquill.so"};
    std::string image{"/usr/share/remarkable-android/session-switching.jpg"};
};

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--quill-library") {
            if (++i >= argc) return false;
            options.quill_library = argv[i];
        } else if (argument == "--image") {
            if (++i >= argc) return false;
            options.image = argv[i];
        } else {
            return false;
        }
    }
    return true;
}

std::uint64_t elapsed_ms(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count());
}

template <typename Function>
bool load_symbol(void* library, const char* name, Function& output) {
    ::dlerror();
    output = reinterpret_cast<Function>(::dlsym(library, name));
    if (const char* error = ::dlerror()) {
        std::cerr << "session-splash: missing Quill symbol " << name << ": " << error << '\n';
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-session-splash [--quill-library PATH] [--image PATH]\n";
        return 2;
    }

    const auto started = std::chrono::steady_clock::now();
    void* library = ::dlopen(options.quill_library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        std::cerr << "session-splash: dlopen Quill: " << ::dlerror() << '\n';
        return 1;
    }

    using int_fn = int (*)();
    using buffer_fn = unsigned char* (*)();
    using swap_fn = unsigned long (*)(int, int, int, int);
    using void_fn = void (*)();
    int_fn init{};
    int_fn width_fn{};
    int_fn height_fn{};
    int_fn stride_fn{};
    int_fn format_fn{};
    buffer_fn buffer_fn_ptr{};
    swap_fn full_swap{};
    void_fn process_events{};
    if (!load_symbol(library, "quill_init", init) ||
        !load_symbol(library, "quill_width", width_fn) ||
        !load_symbol(library, "quill_height", height_fn) ||
        !load_symbol(library, "quill_stride", stride_fn) ||
        !load_symbol(library, "quill_format", format_fn) ||
        !load_symbol(library, "quill_buffer", buffer_fn_ptr) ||
        !load_symbol(library, "quill_swap_color_full", full_swap) ||
        !load_symbol(library, "quill_process_events", process_events)) {
        return 1;
    }

    std::cerr << "session-splash: phase=quill-init-begin elapsed_ms="
              << elapsed_ms(started) << '\n';
    if (init() != 0) {
        std::cerr << "session-splash: Quill initialization failed\n";
        return 1;
    }
    const int width = width_fn();
    const int height = height_fn();
    const int stride = stride_fn();
    unsigned char* pixels = buffer_fn_ptr();
    if (width != static_cast<int>(rm::android::kPanelBufferWidth) ||
        height != static_cast<int>(rm::android::kDisplayHeight) ||
        stride < static_cast<int>(rm::android::kPanelBufferStride) ||
        format_fn() != 4 || pixels == nullptr) {
        std::cerr << "session-splash: incompatible Quill framebuffer geometry\n";
        return 1;
    }
    std::cerr << "session-splash: phase=framebuffer-ready elapsed_ms="
              << elapsed_ms(started) << '\n';

    std::string image_error;
    if (!rm::android::render_splash_bgra(
            options.image, pixels, stride,
            static_cast<int>(rm::android::kDisplayWidth),
            static_cast<int>(rm::android::kDisplayHeight), image_error)) {
        std::cerr << "session-splash: " << image_error << '\n';
        return 1;
    }
    std::cerr << "session-splash: phase=image-ready elapsed_ms=" << elapsed_ms(started) << '\n';
    // The right-hand alignment columns are not panel pixels. Keep the vendor
    // update rectangle on the official logical geometry even though its QImage
    // allocation is wider.
    const unsigned long token = full_swap(
        0, 0, static_cast<int>(rm::android::kDisplayWidth),
        static_cast<int>(rm::android::kDisplayHeight));
    if (token == 0) {
        std::cerr << "session-splash: Quill rejected the full refresh\n";
        return 1;
    }
    process_events();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    process_events();
    std::cerr << "session-splash: phase=swap-submitted elapsed_ms="
              << elapsed_ms(started) << " token=" << token << '\n';
    // Do not dlclose: the vendor engine has no supported teardown operation.
    return 0;
}
