// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_client.h"
#include "rm_android/frame_transport.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

struct rm_frame_client { rm::android::FrameClient implementation; };

namespace {
void copy_error(const std::string& message, char* error, size_t error_size) {
    if (error == nullptr || error_size == 0) return;
    const auto count = std::min(error_size - 1, message.size());
    std::memcpy(error, message.data(), count);
    error[count] = '\0';
}
}

extern "C" rm_frame_client* rm_frame_client_open(const char* socket_path, int rgba_order,
                                                   char* error, size_t error_size) {
    return rm_frame_client_open_format(
        socket_path,
        rgba_order != 0 ? RM_FRAME_PIXEL_FORMAT_RGBA8888
                        : RM_FRAME_PIXEL_FORMAT_XRGB8888,
        error, error_size);
}

extern "C" rm_frame_client* rm_frame_client_open_format(
    const char* socket_path, uint32_t pixel_format, char* error,
    size_t error_size) {
    if (socket_path == nullptr) { copy_error("socket path is null", error, error_size); return nullptr; }
    auto client = std::unique_ptr<rm_frame_client>(new (std::nothrow) rm_frame_client);
    if (!client) { copy_error("allocation failed", error, error_size); return nullptr; }
    std::string message;
    const auto format = static_cast<rm::android::PixelFormat>(pixel_format);
    if (!rm::android::supported_pixel_format(format)) {
        copy_error("unsupported pixel format", error, error_size);
        return nullptr;
    }
    if (!client->implementation.connect_to(socket_path, format, message)) {
        copy_error(message, error, error_size); return nullptr;
    }
    return client.release();
}

extern "C" void* rm_frame_client_buffer(rm_frame_client* client, uint32_t buffer_index,
                                          size_t* byte_count) {
    if (client == nullptr) return nullptr;
    auto buffer = client->implementation.buffer(buffer_index);
    if (byte_count != nullptr) *byte_count = buffer.size();
    return buffer.data();
}

extern "C" int rm_frame_client_supports_direct_fd(const rm_frame_client* client) {
    return client != nullptr && client->implementation.supports_direct_fd() ? 1 : 0;
}

extern "C" int rm_frame_client_supports_rgb565(const rm_frame_client* client) {
    return client != nullptr && client->implementation.supports_rgb565() ? 1 : 0;
}

extern "C" int rm_frame_client_is_disconnected(const rm_frame_client* client) {
    return client == nullptr || client->implementation.disconnected() ? 1 : 0;
}

namespace {
rm::android::Present make_present(uint64_t sequence, uint64_t timestamp_ns,
                                  uint32_t buffer_index, uint32_t hints,
                                  const rm_frame_rect* damage, uint32_t damage_count,
                                  uint32_t row_stride_bytes, int rgba_order,
                                  uint64_t acquire_wait_ns,
                                  uint64_t copy_ns) {
    rm::android::Present present;
    present.sequence = sequence;
    present.timestamp_ns = timestamp_ns;
    present.buffer_index = buffer_index;
    present.content_hints = hints;
    present.pixel_format = rgba_order != 0 ? rm::android::PixelFormat::rgba8888
                                           : rm::android::PixelFormat::xrgb8888;
    present.row_stride_bytes = row_stride_bytes;
    present.acquire_wait_ns = acquire_wait_ns;
    present.copy_ns = copy_ns;
    present.damage.reserve(damage_count);
    for (uint32_t i = 0; i < damage_count; ++i)
        present.damage.push_back({damage[i].x, damage[i].y, damage[i].width, damage[i].height});
    return present;
}

rm::android::Present make_present_format(
    uint64_t sequence, uint64_t timestamp_ns, uint32_t buffer_index,
    uint32_t hints, const rm_frame_rect* damage, uint32_t damage_count,
    uint32_t row_stride_bytes, uint32_t pixel_format,
    uint64_t acquire_wait_ns, uint64_t copy_ns) {
    auto present = make_present(sequence, timestamp_ns, buffer_index, hints,
                                damage, damage_count, row_stride_bytes, 0,
                                acquire_wait_ns, copy_ns);
    present.pixel_format = static_cast<rm::android::PixelFormat>(pixel_format);
    return present;
}
}

extern "C" int rm_frame_client_present(rm_frame_client* client, uint64_t sequence,
                                         uint64_t timestamp_ns, uint32_t buffer_index,
                                         uint32_t hints, const rm_frame_rect* damage,
                                         uint32_t damage_count, char* error,
                                         size_t error_size) {
    return rm_frame_client_present_timed(client, sequence, timestamp_ns, buffer_index,
                                         hints, damage, damage_count, 0, 0,
                                         error, error_size);
}

extern "C" int rm_frame_client_present_timed(rm_frame_client* client, uint64_t sequence,
                                                uint64_t timestamp_ns, uint32_t buffer_index,
                                                uint32_t hints, const rm_frame_rect* damage,
                                                uint32_t damage_count,
                                                uint64_t acquire_wait_ns, uint64_t copy_ns,
                                                char* error, size_t error_size) {
    if (client == nullptr || damage == nullptr || damage_count == 0) {
        copy_error("client and non-empty damage are required", error, error_size); return -1;
    }
    auto present = make_present(sequence, timestamp_ns, buffer_index, hints, damage,
                                damage_count, rm::android::kDisplayStride, 0,
                                acquire_wait_ns, copy_ns);
    std::string message;
    if (!client->implementation.present(present, message)) {
        copy_error(message, error, error_size); return -1;
    }
    return 0;
}

extern "C" int rm_frame_client_present_direct(rm_frame_client* client, uint64_t sequence,
                                                 uint64_t timestamp_ns, int frame_fd,
                                                 uint32_t row_stride_bytes,
                                                 int rgba_order, uint32_t hints,
                                                 const rm_frame_rect* damage,
                                                 uint32_t damage_count,
                                                 uint64_t acquire_wait_ns,
                                                 char* error, size_t error_size) {
    return rm_frame_client_present_direct_format(
        client, sequence, timestamp_ns, frame_fd, row_stride_bytes,
        rgba_order != 0 ? RM_FRAME_PIXEL_FORMAT_RGBA8888
                        : RM_FRAME_PIXEL_FORMAT_XRGB8888,
        hints, damage, damage_count, acquire_wait_ns, error, error_size);
}

extern "C" int rm_frame_client_present_direct_format(
    rm_frame_client* client, uint64_t sequence, uint64_t timestamp_ns,
    int frame_fd, uint32_t row_stride_bytes, uint32_t pixel_format,
    uint32_t hints, const rm_frame_rect* damage, uint32_t damage_count,
    uint64_t acquire_wait_ns, char* error, size_t error_size) {
    if (client == nullptr || frame_fd < 0 || damage == nullptr || damage_count == 0) {
        copy_error("client, frame descriptor, and non-empty damage are required",
                   error, error_size);
        return -1;
    }
    const auto format = static_cast<rm::android::PixelFormat>(pixel_format);
    if (!rm::android::supported_pixel_format(format)) {
        copy_error("unsupported pixel format", error, error_size);
        return -1;
    }
    auto present = make_present_format(sequence, timestamp_ns, 0, hints, damage,
                                       damage_count, row_stride_bytes, pixel_format,
                                       acquire_wait_ns, 0);
    std::string message;
    if (!client->implementation.present_fd(present, frame_fd, message)) {
        copy_error(message, error, error_size);
        return -1;
    }
    return 0;
}

extern "C" void rm_frame_client_close(rm_frame_client* client) { delete client; }
