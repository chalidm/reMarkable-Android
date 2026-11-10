// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace rm::android {

inline constexpr std::uint32_t kDisplaySnapshotMagic = 0x50534d52U; // "RMSP" LE
inline constexpr std::uint16_t kDisplaySnapshotVersion = 1;

#pragma pack(push, 1)
struct DisplaySnapshotRequestWire {
    std::uint32_t magic{};
    std::uint16_t version{};
    std::uint16_t size{};
    std::int32_t x{};
    std::int32_t y{};
    std::int32_t width{};
    std::int32_t height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
};

struct DisplaySnapshotResponseWire {
    std::uint32_t magic{};
    std::uint16_t version{};
    std::uint16_t size{};
    std::int32_t status{};
    std::uint32_t pixel_format{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t row_stride_bytes{};
    std::uint32_t payload_bytes{};
};
#pragma pack(pop)

static_assert(sizeof(DisplaySnapshotRequestWire) == 32);
static_assert(sizeof(DisplaySnapshotResponseWire) == 32);

// Produce a bounded RGB565 crop from displayd's cacheable 32-bit canonical
// frame. Sampling is nearest-neighbour and never allocates an intermediate
// full-screen image.
[[nodiscard]] bool make_display_snapshot_rgb565(
    std::span<const std::byte> canonical_frame, PixelFormat canonical_format,
    const DisplaySnapshotRequestWire& request, std::vector<std::byte>& output,
    std::string& error);

class DisplaySnapshotServer {
public:
    using Provider = std::function<bool(const DisplaySnapshotRequestWire&,
                                        std::vector<std::byte>&, std::string&)>;

    DisplaySnapshotServer() = default;
    ~DisplaySnapshotServer();
    DisplaySnapshotServer(const DisplaySnapshotServer&) = delete;
    DisplaySnapshotServer& operator=(const DisplaySnapshotServer&) = delete;

    [[nodiscard]] bool start(const std::string& path, unsigned socket_gid,
                             Provider provider, std::string& error);
    void stop() noexcept;

private:
    void run() noexcept;
    void serve(int client) noexcept;

    std::string path_;
    Provider provider_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace rm::android
