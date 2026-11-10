// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/input_transform.hpp"

#include <cstdint>

namespace rm::android {

inline constexpr std::uint32_t kInkMagic = 0x524d494eU; // "RMIN"
inline constexpr std::uint16_t kInkProtocolVersion = 3;

enum class InkEventKind : std::uint16_t {
    segment = 1,
    stroke_end = 2,
    clear = 3,
    stroke_begin = 4,
    frame_commit = 5,
    session_start = 6,
    // Raw marker contact while the mutually-exclusive pen-refresh mode is
    // active. rm-inkd exclusively owns the physical marker stream, so Android
    // receives none of this gesture. No coordinates or document data are
    // carried: displayd simply re-presents its complete canonical frame with
    // the full-panel waveform.
    panel_refresh = 7,
};

enum InkEventFlag : std::uint16_t {
    ink_flag_none = 0,
    // The client publishes the newest input sample actually rasterized by its
    // View. displayd may then acknowledge intermediate Android frames without
    // putting them on glass while the host overlay owns the active stroke.
    ink_flag_explicit_frame_commits = 1U << 0,
    // A generic Android client cannot publish an app-specific draw watermark.
    // In this mode displayd compares completed-stroke regions in incoming
    // SurfaceFlinger frames with its last canonical frame and releases only a
    // frame that contains the app's own stroke (or the bounded safety timer).
    ink_flag_automatic_frame_commits = 1U << 1,
};

#pragma pack(push, 1)
struct InkEventWire {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t size;
    InkEventKind kind;
    std::uint16_t reserved;
    std::int32_t from_x;
    std::int32_t from_y;
    std::int32_t to_x;
    std::int32_t to_y;
    std::uint16_t pressure;
    std::uint16_t width_px;
    std::uint32_t rgba;
    // segment / boundaries: kernel CLOCK_MONOTONIC input timestamp.
    // frame_commit: newest input timestamp included in the app's rendered
    // backing store (the committed-sample watermark).
    std::uint64_t event_time_ns;
    // Time at which rm-inkd observed a kernel event, or the app completed the
    // onDraw containing a frame_commit watermark. Both use CLOCK_MONOTONIC.
    std::uint64_t observed_time_ns;
    // frame_commit only: app onDraw duration, for latency diagnostics.
    std::uint64_t duration_ns;
    // segment: sequence within the current stroke. frame_commit: number of
    // samples incorporated since the preceding published watermark.
    std::uint32_t detail;
};
#pragma pack(pop)

static_assert(sizeof(InkEventWire) == 64);

[[nodiscard]] inline constexpr bool valid_ink_event_header(
    const InkEventWire& event) noexcept {
    if (event.magic != kInkMagic || event.version != kInkProtocolVersion ||
        event.size != sizeof(InkEventWire)) return false;
    switch (event.kind) {
    case InkEventKind::segment:
    case InkEventKind::stroke_end:
    case InkEventKind::clear:
    case InkEventKind::stroke_begin:
    case InkEventKind::frame_commit:
    case InkEventKind::session_start:
    case InkEventKind::panel_refresh:
        return true;
    }
    return false;
}

} // namespace rm::android
