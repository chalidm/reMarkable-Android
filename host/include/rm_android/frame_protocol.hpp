// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace rm::android {

#ifndef RM_ANDROID_DISPLAY_WIDTH
#define RM_ANDROID_DISPLAY_WIDTH 1620
#endif
#ifndef RM_ANDROID_DISPLAY_HEIGHT
#define RM_ANDROID_DISPLAY_HEIGHT 2160
#endif
#ifndef RM_ANDROID_DISPLAY_DPI
#define RM_ANDROID_DISPLAY_DPI 228
#endif
#ifndef RM_ANDROID_PANEL_BUFFER_WIDTH
#define RM_ANDROID_PANEL_BUFFER_WIDTH RM_ANDROID_DISPLAY_WIDTH
#endif
#ifndef RM_ANDROID_FREEZE_STANDBY_BASE
#define RM_ANDROID_FREEZE_STANDBY_BASE 0
#endif

inline constexpr std::uint32_t kFrameMagic = 0x524d4652U; // "RMFR"
inline constexpr std::uint16_t kFrameProtocolVersion = 3;
inline constexpr std::uint32_t kDisplayWidth = RM_ANDROID_DISPLAY_WIDTH;
inline constexpr std::uint32_t kDisplayHeight = RM_ANDROID_DISPLAY_HEIGHT;
inline constexpr std::uint32_t kDisplayDpi = RM_ANDROID_DISPLAY_DPI;
// Quill may expose a row-aligned RGB32 backing image wider than the visible
// panel. Chiappa is 954 logical pixels but its pinned 3.27 engine allocates a
// 960-pixel QImage. This is never a wire or Android geometry: coordinates and
// damage remain clipped to kDisplayWidth.
inline constexpr std::uint32_t kPanelBufferWidth =
    RM_ANDROID_PANEL_BUFFER_WIDTH;
// Only Paper Pro Move needs a frozen standby backing frame. Its CPU/staging
// composition path can make the live vendor buffer black during screen-off;
// Paper Pro retains its established zero-copy standby behavior.
inline constexpr bool kRequiresFrozenStandbyBase =
    RM_ANDROID_FREEZE_STANDBY_BASE != 0;
static_assert(kPanelBufferWidth >= kDisplayWidth);
// SystemUI's collapsed status bar is 36 dp and InkLauncher uses the standard
// 60 dp taskbar. Android rounds their far edge up to a whole physical pixel.
// Deriving these values keeps damage-band policy aligned on both 228 dpi
// Ferrari and 264 dpi Chiappa builds.
inline constexpr std::uint32_t kStatusBarHeight =
    (36U * kDisplayDpi + 159U) / 160U;
inline constexpr std::uint32_t kNavigationBarHeight =
    (60U * kDisplayDpi + 159U) / 160U;
inline constexpr std::uint32_t kBytesPerPixel = 4;
inline constexpr std::uint32_t kDisplayStride = kDisplayWidth * kBytesPerPixel;
inline constexpr std::uint32_t kPanelBufferStride =
    kPanelBufferWidth * kBytesPerPixel;
// Direct linear allocations may pad each row for the GPU. Keep the protocol
// bounded so an invalid guest packet cannot make displayd map an arbitrary
// amount of memory while leaving ample room for realistic GPU alignment.
inline constexpr std::uint32_t kMaxFrameStride = 64U * 1024U;
// Presentation is synchronous. One staging buffer is sufficient for clients
// that cannot export their source allocation directly, while protocol v3 can
// attach an FD and describe the linear allocation's padded row stride.
inline constexpr std::uint32_t kBufferCount = 1;
inline constexpr std::uint32_t kMaxDamageRects = 64;
// Color-clean's minute-clock exception keeps more fragments than ordinary
// producer damage so a glyph does not turn its coloured bounding box into
// unchanged panel work. Keep this below the wire limit and small enough that
// the QRect-only Quill shim cannot flood the vendor queue.
inline constexpr std::uint32_t kMaxPreciseDamageRects = 24;

enum FrameCapability : std::uint32_t {
    capability_none = 0,
    capability_direct_fd = 1U << 0,
    capability_timing = 1U << 1,
    // A successful presentation ACK may ask the producer to invalidate and
    // send one complete frame after a quiet interval. This lets displayd drop
    // intermediate motion frames without retaining a DMA-BUF after ACK.
    capability_repaint_ack = 1U << 2,
    // The repaint produced for a positive ACK is tagged as an exact repair,
    // distinct from a user/resume full refresh. Hosts may then consume a
    // complete buffer while updating only the repaired panel tiles with a
    // non-flashing quality waveform. Keep this separate from repaint_ack so
    // mixed old/new host and guest binaries retain the conservative full
    // refresh behavior.
    capability_exact_repair = 1U << 3,
    // The host may send an unsolicited exact-repaint request on the same
    // socket. It lets a host whose canonical image is incomplete ask for one
    // complete frame while the guest is otherwise idle, instead of waiting for
    // an unrelated application to happen to draw. The packet is the size and
    // shape of an acknowledgement with a status no acknowledgement can carry,
    // so a client that reads one while awaiting an ACK can act on it and keep
    // reading without any framing ambiguity.
    capability_repaint_push = 1U << 4,
    // Bit 5 belonged to the retired multi-layer experiment. Keep it reserved
    // for protocol-v3 compatibility; no current endpoint advertises it.
    // Both endpoints understand the RGB565 staging/direct encoding. A guest
    // must not send format 3 unless this bit was returned by the server: that
    // makes a new guest safe against an older host during a reversible deploy.
    capability_rgb565 = 1U << 6,
};

enum PresentAckStatus : std::int32_t {
    present_ack_ok = 0,
    present_ack_repaint_requested = 1,
    // Not an acknowledgement: an unsolicited host request for one exact frame.
    // Only ever sent when capability_repaint_push was negotiated.
    present_control_exact_repaint = 2,
};

enum PresentFlag : std::uint32_t {
    present_flag_none = 0,
    present_flag_direct_fd = 1U << 0,
    // Bit 1 belonged to the retired multi-layer experiment.
};

enum class PixelFormat : std::uint32_t {
    xrgb8888 = 1,
    rgba8888 = 2,
    // 16-bit little-endian 5-6-5. The panel cannot show more than this, so a
    // 565 client target halves every full-screen composition buffer and the
    // bytes the host scans, while the host canonical stays 32-bit: only the
    // source read expands. Staging producers use width * 2; direct allocations
    // may declare a larger, pixel-aligned GPU row stride.
    rgb565 = 3,
};

// Bytes per source pixel for a wire format. The host's canonical frame is
// always 32-bit regardless; this is only the size of an incoming pixel.
[[nodiscard]] inline constexpr std::uint32_t bytes_per_pixel(
    PixelFormat format) noexcept {
    return format == PixelFormat::rgb565 ? 2U : 4U;
}

[[nodiscard]] inline constexpr bool supported_pixel_format(
    PixelFormat format) noexcept {
    return format == PixelFormat::xrgb8888 || format == PixelFormat::rgba8888 ||
           format == PixelFormat::rgb565;
}

// The packed (unpadded) row stride a staging present of this format uses.
[[nodiscard]] inline constexpr std::uint32_t packed_row_stride(
    std::uint32_t width, PixelFormat format) noexcept {
    return width * bytes_per_pixel(format);
}

// Expand one little-endian RGB565 pixel to the 32-bit canonical word, whose
// memory bytes are [blue, green, red, 0xff] - the same order xrgb8888 uses,
// so the differ and copy paths treat an expanded 565 pixel identically to a
// native one. 5/6-bit channels are bit-replicated to 8 bits so pure white
// (0xffff) maps to 0xff/0xff/0xff exactly.
[[nodiscard]] inline constexpr std::uint32_t expand_rgb565(
    std::uint16_t pixel) noexcept {
    const std::uint32_t r5 = (pixel >> 11) & 0x1fU;
    const std::uint32_t g6 = (pixel >> 5) & 0x3fU;
    const std::uint32_t b5 = pixel & 0x1fU;
    const std::uint32_t red = (r5 << 3) | (r5 >> 2);
    const std::uint32_t green = (g6 << 2) | (g6 >> 4);
    const std::uint32_t blue = (b5 << 3) | (b5 >> 2);
    return blue | (green << 8U) | (red << 16U) | 0xff000000U;
}

// Pack an 8-bit RGB triplet with the same channel truncation used by an
// RGB565 client target. This is used for bounded host mailboxes and snapshots;
// the panel cannot reproduce the discarded low bits, so retaining them in two
// additional full-screen owner slots only consumes RAM.
[[nodiscard]] inline constexpr std::uint16_t pack_rgb565(
    std::uint8_t red, std::uint8_t green, std::uint8_t blue) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(red >> 3U) << 11U) |
        (static_cast<std::uint16_t>(green >> 2U) << 5U) |
        static_cast<std::uint16_t>(blue >> 3U));
}

// Expand a complete padded RGB565 frame into tightly packed XRGB canonical
// bytes. Shared by displayd's live ingestion path and TileDiffer's standalone
// entry points so tests exercise the exact converter deployed on the device.
[[nodiscard]] inline bool expand_rgb565_frame(
    std::span<const std::byte> source, std::uint32_t width,
    std::uint32_t height, std::uint32_t source_stride,
    std::vector<std::byte>& destination) {
    const auto packed_source = static_cast<std::uint64_t>(width) * 2U;
    const auto source_bytes = static_cast<std::uint64_t>(source_stride) * height;
    const auto output_stride = static_cast<std::uint64_t>(width) * 4U;
    const auto output_bytes = output_stride * height;
    if (source_stride < packed_source || source_bytes > source.size() ||
        output_bytes > std::numeric_limits<std::size_t>::max())
        return false;
    destination.resize(static_cast<std::size_t>(output_bytes));
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto* src = source.data() + static_cast<std::size_t>(y) * source_stride;
        auto* dst = destination.data() + static_cast<std::size_t>(y) *
                    static_cast<std::size_t>(output_stride);
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint16_t packed = 0;
            std::memcpy(&packed, src + static_cast<std::size_t>(x) * 2U,
                        sizeof(packed));
            const std::uint32_t word = expand_rgb565(packed);
            std::memcpy(dst + static_cast<std::size_t>(x) * 4U, &word,
                        sizeof(word));
        }
    }
    return true;
}

enum ContentHint : std::uint32_t {
    hint_none = 0,
    hint_interactive = 1U << 0,
    hint_text = 1U << 1,
    hint_color = 1U << 2,
    hint_animation = 1U << 3,
    hint_ink = 1U << 4,
    hint_force_full = 1U << 5,
    hint_stroke_committed = 1U << 6,
    // Bit 7 is reserved after retirement of the row-sampled motion protocol.
    // The producer deliberately declares full damage so the host can repair
    // every skipped tile, but this is not a request for a flashing
    // full-panel waveform. TileDiffer narrows the panel update back to the
    // pixels that differ from its canonical frame.
    hint_exact_repair = 1U << 8,
    // Bit 9 belonged to the retired bounded-overlay experiment.
};

struct Rect {
    std::int32_t x{};
    std::int32_t y{};
    std::int32_t width{};
    std::int32_t height{};

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] Rect clipped(std::int32_t max_width, std::int32_t max_height) const noexcept;
    [[nodiscard]] bool touches(const Rect& other) const noexcept;
    [[nodiscard]] Rect united(const Rect& other) const noexcept;
    friend bool operator==(const Rect&, const Rect&) = default;
};

#pragma pack(push, 1)
struct ClientHelloWire {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t size;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride;
    std::uint32_t pixel_format;
    std::uint32_t capabilities;
    std::uint32_t reserved;
};

struct ServerHelloWire {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t size;
    std::int32_t status;
    std::uint32_t buffer_count;
    std::uint64_t bytes_per_buffer;
    std::uint32_t capabilities;
    std::uint32_t reserved;
};

struct PresentWire {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t size;
    std::uint64_t sequence;
    std::uint64_t timestamp_ns;
    std::uint32_t buffer_index;
    std::uint32_t content_hints;
    std::uint32_t damage_count;
    std::uint32_t flags;
    std::uint32_t pixel_format;
    std::uint32_t row_stride_bytes;
    std::uint64_t acquire_wait_ns;
    std::uint64_t copy_ns;
};

struct RectWire {
    std::int32_t x;
    std::int32_t y;
    std::int32_t width;
    std::int32_t height;
};

struct PresentAckWire {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t size;
    std::int32_t status;
    std::uint32_t buffer_index;
    std::uint64_t sequence;
};

#pragma pack(pop)

static_assert(sizeof(ClientHelloWire) == 32);
static_assert(sizeof(ServerHelloWire) == 32);
static_assert(sizeof(PresentWire) == 64);
static_assert(sizeof(PresentAckWire) == 24);
static_assert(sizeof(RectWire) == 16);

struct Present {
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    std::uint32_t buffer_index{};
    std::uint32_t content_hints{};
    PixelFormat pixel_format{PixelFormat::xrgb8888};
    std::uint32_t flags{};
    std::uint32_t row_stride_bytes{kDisplayStride};
    std::uint64_t acquire_wait_ns{};
    std::uint64_t copy_ns{};
    std::vector<Rect> damage;
};

[[nodiscard]] bool validate_geometry(std::uint32_t width, std::uint32_t height,
                                     std::uint32_t stride, PixelFormat format,
                                     std::string& error);
[[nodiscard]] std::vector<Rect> normalize_damage(std::span<const Rect> damage,
                                                 std::int32_t width = kDisplayWidth,
                                                 std::int32_t height = kDisplayHeight);
// Exact covered area of possibly overlapping rectangles. Unlike summing
// bounding boxes, this cannot promote duplicated damage declarations into a
// false large-motion candidate.
[[nodiscard]] std::uint64_t damage_area(std::span<const Rect> damage,
                                        std::int32_t width = kDisplayWidth,
                                        std::int32_t height = kDisplayHeight);

// Quill has a fixed cost for every submitted rectangle. Merge nearby regions
// when the extra panel area is cheaper than another update call, while keeping
// the original (exact) damage available to the framebuffer copy path.
[[nodiscard]] std::vector<Rect> coalesce_damage_for_submission(
    std::span<const Rect> damage, std::int32_t width = kDisplayWidth,
    std::int32_t height = kDisplayHeight);

// Clip and bound pixel-derived damage without first joining touching
// rectangles. Ordinary normalize_damage() intentionally turns connected
// tile regions into bounding boxes; that is wrong for a clock glyph over a
// coloured surface because every unchanged pixel inside the box is physically
// re-driven. Zero-fill joins are still collapsed and, only when required to
// meet `maximum_rects`, the least-expensive remaining pairs are combined.
[[nodiscard]] std::vector<Rect> coalesce_precise_damage_for_submission(
    std::span<const Rect> damage, std::int32_t width = kDisplayWidth,
    std::int32_t height = kDisplayHeight,
    std::size_t maximum_rects = kMaxPreciseDamageRects);

} // namespace rm::android
