// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace rm::android {

enum class SettledRefreshKind {
    full_panel,
    full_panel_region_endpoint,
    mono_quality_region,
};

// A host-local handoff from androidd to displayd. The request ID distinguishes
// an RPC-backed request from a direct SIGHUP (which remains a full-panel
// compatibility request) without consuming or unlinking a shared file.
struct SettledRefreshRequest {
    std::uint64_t request_id{};
    SettledRefreshKind kind{SettledRefreshKind::full_panel};
    Rect region{0, 0, static_cast<std::int32_t>(kDisplayWidth),
                static_cast<std::int32_t>(kDisplayHeight)};

    bool operator==(const SettledRefreshRequest&) const = default;
};

[[nodiscard]] bool valid_settled_refresh_request(
    const SettledRefreshRequest& request) noexcept;
[[nodiscard]] std::string serialize_settled_refresh_request(
    const SettledRefreshRequest& request);
[[nodiscard]] std::optional<SettledRefreshRequest> parse_settled_refresh_request(
    std::string_view text);
[[nodiscard]] bool damage_intersects_region(
    std::span<const Rect> damage, const Rect& region) noexcept;

// A completed whole-panel waveform can satisfy an older whole-panel settled
// request when it was enqueued after both that request and the newest relevant
// frame. A full-region endpoint still actuates the whole panel; its region only
// scopes which frame activity can move the quiet boundary. Bounded
// mono-quality refreshes are never subsumed because they have different panel
// semantics.
[[nodiscard]] bool completed_full_refresh_subsumes_settled_request(
    SettledRefreshKind kind, std::uint64_t requested_at_ns,
    std::uint64_t frame_activity_ns,
    std::uint64_t full_refresh_enqueued_ns) noexcept;

// The startup gate places the exact Home frame on glass while Home may publish
// its normal settled endpoint just before or just after that operation. Treat
// the clean as a one-shot completion for that full-panel endpoint while its
// grace token is live, but only if substantive content-band activity has not
// advanced since the clean. Other settled endpoints retain their actuator.
[[nodiscard]] bool startup_clean_subsumes_home_refresh(
    SettledRefreshKind kind, std::uint64_t now_ns,
    std::uint64_t current_content_activity_ns,
    std::uint64_t startup_clean_completed_ns,
    std::uint64_t startup_content_activity_ns,
    std::uint64_t grace_ns) noexcept;

// Every semantic cleanup owner ultimately performs the same whole-panel
// pigment cycle. A settled Home/SystemUI request waits while one of these
// owners is already moving toward a verified endpoint, then lets that newer
// completion satisfy its generation instead of adding another flash.
[[nodiscard]] bool settled_refresh_waits_for_terminal_owner(
    bool motion_active, bool deferred_refresh_active,
    bool animation_probe_pending, bool exact_cleanup_pending,
    bool activity_cleanup_due, bool reader_cleanup_due) noexcept;

} // namespace rm::android
