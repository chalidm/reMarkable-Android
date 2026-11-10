// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/splash_image.hpp"

#include <algorithm>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <jpeglib.h>
#include <vector>

namespace rm::android {
namespace {

struct JpegImage {
    int width{};
    int height{};
    std::vector<unsigned char> rgb;
};

struct JpegError {
    jpeg_error_mgr base{};
    std::jmp_buf jump{};
    char message[JMSG_LENGTH_MAX]{};
};

extern "C" void splash_jpeg_error(j_common_ptr decoder) {
    auto* error = reinterpret_cast<JpegError*>(decoder->err);
    decoder->err->format_message(decoder, error->message);
    std::longjmp(error->jump, 1);
}

bool decode_jpeg(const std::string& path, JpegImage& image, std::string& message) {
    FILE* input = std::fopen(path.c_str(), "rb");
    if (input == nullptr) {
        message = "cannot open " + path;
        return false;
    }

    jpeg_decompress_struct decoder{};
    JpegError error{};
    decoder.err = jpeg_std_error(&error.base);
    error.base.error_exit = splash_jpeg_error;
    volatile bool decoder_created = false;
    if (setjmp(error.jump) != 0) {
        if (decoder_created) jpeg_destroy_decompress(&decoder);
        std::fclose(input);
        message = error.message;
        return false;
    }

    jpeg_create_decompress(&decoder);
    decoder_created = true;
    jpeg_stdio_src(&decoder, input);
    jpeg_read_header(&decoder, TRUE);
    decoder.out_color_space = JCS_RGB;
    jpeg_start_decompress(&decoder);
    if (decoder.output_width == 0 || decoder.output_height == 0 ||
        decoder.output_width > 8192 || decoder.output_height > 8192 ||
        decoder.output_components != 3) {
        jpeg_abort_decompress(&decoder);
        jpeg_destroy_decompress(&decoder);
        std::fclose(input);
        message = "unsupported JPEG geometry or color format";
        return false;
    }

    image.width = static_cast<int>(decoder.output_width);
    image.height = static_cast<int>(decoder.output_height);
    const std::size_t row_bytes = static_cast<std::size_t>(image.width) * 3U;
    image.rgb.resize(row_bytes * static_cast<std::size_t>(image.height));
    while (decoder.output_scanline < decoder.output_height) {
        JSAMPROW row = image.rgb.data() +
                       static_cast<std::size_t>(decoder.output_scanline) * row_bytes;
        if (jpeg_read_scanlines(&decoder, &row, 1) != 1) {
            jpeg_abort_decompress(&decoder);
            jpeg_destroy_decompress(&decoder);
            std::fclose(input);
            message = "JPEG decoder returned a short image";
            return false;
        }
    }
    jpeg_finish_decompress(&decoder);
    jpeg_destroy_decompress(&decoder);
    std::fclose(input);
    return true;
}

struct AxisSample {
    int first{};
    int second{};
    std::uint32_t weight{};
};

AxisSample axis_sample(int output, int output_size, int input_size) {
    if (output_size <= 1 || input_size <= 1) return {};
    const std::uint64_t fixed =
        static_cast<std::uint64_t>(output) * static_cast<std::uint64_t>(input_size - 1) *
        65536ULL / static_cast<std::uint64_t>(output_size - 1);
    const int first = static_cast<int>(fixed >> 16);
    return {first, first + (first + 1 < input_size ? 1 : 0),
            static_cast<std::uint32_t>(fixed & 0xffffU)};
}

unsigned char bilinear_channel(unsigned char top_left, unsigned char top_right,
                               unsigned char bottom_left, unsigned char bottom_right,
                               std::uint32_t x_weight, std::uint32_t y_weight) {
    constexpr std::uint32_t one = 65536U;
    const std::uint32_t top = top_left * (one - x_weight) + top_right * x_weight;
    const std::uint32_t bottom =
        bottom_left * (one - x_weight) + bottom_right * x_weight;
    const std::uint64_t value =
        static_cast<std::uint64_t>(top) * (one - y_weight) +
        static_cast<std::uint64_t>(bottom) * y_weight;
    return static_cast<unsigned char>((value + (1ULL << 31)) >> 32);
}

bool render_image(const JpegImage& image, unsigned char* output, int stride,
                  int output_width, int output_height) {
    if (image.width <= 0 || image.height <= 0 || image.rgb.empty() || output == nullptr ||
        output_width <= 0 || output_height <= 0 ||
        stride < static_cast<std::int64_t>(output_width) * 4)
        return false;

    // Maximal contain-fit with integer rounding. Exact-aspect artwork keeps
    // the historical full-panel result byte-for-byte; the shared 3:4 artwork
    // receives white letterboxing on the narrower Paper Pro Move panel.
    int rendered_width = output_width;
    int rendered_height = output_height;
    const auto source_cross =
        static_cast<std::int64_t>(image.width) * output_height;
    const auto output_cross =
        static_cast<std::int64_t>(image.height) * output_width;
    if (source_cross > output_cross) {
        rendered_height = std::max(1, static_cast<int>(
            (static_cast<std::int64_t>(image.height) * output_width +
             image.width / 2) / image.width));
    } else if (source_cross < output_cross) {
        rendered_width = std::max(1, static_cast<int>(
            (static_cast<std::int64_t>(image.width) * output_height +
             image.height / 2) / image.height));
    }
    rendered_width = std::min(rendered_width, output_width);
    rendered_height = std::min(rendered_height, output_height);
    const int left = (output_width - rendered_width) / 2;
    const int top = (output_height - rendered_height) / 2;

    for (int y = 0; y < output_height; ++y) {
        auto* destination = output + static_cast<std::size_t>(y) *
                                         static_cast<std::size_t>(stride);
        std::fill_n(destination, static_cast<std::size_t>(output_width) * 4U,
                    static_cast<unsigned char>(0xff));
    }

    std::vector<AxisSample> columns(static_cast<std::size_t>(rendered_width));
    for (int x = 0; x < rendered_width; ++x)
        columns[static_cast<std::size_t>(x)] =
            axis_sample(x, rendered_width, image.width);

    const std::size_t input_stride = static_cast<std::size_t>(image.width) * 3U;
    for (int y = 0; y < rendered_height; ++y) {
        const auto row = axis_sample(y, rendered_height, image.height);
        unsigned char* destination =
            output + static_cast<std::size_t>(y + top) * static_cast<std::size_t>(stride) +
            static_cast<std::size_t>(left) * 4U;
        for (int x = 0; x < rendered_width; ++x) {
            const auto column = columns[static_cast<std::size_t>(x)];
            const auto* top_left = image.rgb.data() +
                static_cast<std::size_t>(row.first) * input_stride +
                static_cast<std::size_t>(column.first) * 3U;
            const auto* top_right = image.rgb.data() +
                static_cast<std::size_t>(row.first) * input_stride +
                static_cast<std::size_t>(column.second) * 3U;
            const auto* bottom_left = image.rgb.data() +
                static_cast<std::size_t>(row.second) * input_stride +
                static_cast<std::size_t>(column.first) * 3U;
            const auto* bottom_right = image.rgb.data() +
                static_cast<std::size_t>(row.second) * input_stride +
                static_cast<std::size_t>(column.second) * 3U;
            // libjpeg outputs RGB; Quill's framebuffer is byte-native BGRA.
            destination[0] = bilinear_channel(top_left[2], top_right[2],
                                               bottom_left[2], bottom_right[2],
                                               column.weight, row.weight);
            destination[1] = bilinear_channel(top_left[1], top_right[1],
                                               bottom_left[1], bottom_right[1],
                                               column.weight, row.weight);
            destination[2] = bilinear_channel(top_left[0], top_right[0],
                                               bottom_left[0], bottom_right[0],
                                               column.weight, row.weight);
            destination[3] = 0xff;
            destination += 4;
        }
    }
    return true;
}

} // namespace

bool render_splash_bgra(const std::string& jpeg_path, unsigned char* destination,
                        int stride, int width, int height, std::string& error) {
    JpegImage image;
    if (!decode_jpeg(jpeg_path, image, error)) return false;
    if (!render_image(image, destination, stride, width, height)) {
        error = "image cannot be fitted into the panel framebuffer";
        return false;
    }
    return true;
}

} // namespace rm::android
