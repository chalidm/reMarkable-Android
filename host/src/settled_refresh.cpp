// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/settled_refresh.hpp"

#include <cstdint>
#include <sstream>
#include <string>

namespace rm::android {
namespace {

constexpr Rect whole_panel() {
    return {0, 0, static_cast<std::int32_t>(kDisplayWidth),
            static_cast<std::int32_t>(kDisplayHeight)};
}

bool valid_region(const Rect& region) noexcept {
    if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0)
        return false;
    const auto right = static_cast<std::int64_t>(region.x) + region.width;
    const auto bottom = static_cast<std::int64_t>(region.y) + region.height;
    return right <= kDisplayWidth && bottom <= kDisplayHeight;
}

} // namespace

bool valid_settled_refresh_request(const SettledRefreshRequest& request) noexcept {
    if (request.request_id == 0) return false;
    if (request.kind == SettledRefreshKind::full_panel)
        return request.region == whole_panel();
    return (request.kind == SettledRefreshKind::full_panel_region_endpoint ||
            request.kind == SettledRefreshKind::mono_quality_region) &&
        valid_region(request.region);
}

std::string serialize_settled_refresh_request(const SettledRefreshRequest& request) {
    if (!valid_settled_refresh_request(request)) return {};
    std::ostringstream output;
    output << "v1 " << request.request_id << ' ';
    if (request.kind == SettledRefreshKind::full_panel) {
        output << "full\n";
    } else if (request.kind == SettledRefreshKind::full_panel_region_endpoint) {
        output << "full-region-endpoint " << request.region.x << ' '
               << request.region.y << ' ' << request.region.width << ' '
               << request.region.height << '\n';
    } else {
        output << "mono-quality-region " << request.region.x << ' ' << request.region.y
               << ' ' << request.region.width << ' ' << request.region.height << '\n';
    }
    return output.str();
}

std::optional<SettledRefreshRequest> parse_settled_refresh_request(
    std::string_view text) {
    std::istringstream input{std::string(text)};
    std::string version;
    std::string kind;
    SettledRefreshRequest request;
    if (!(input >> version >> request.request_id >> kind) || version != "v1")
        return std::nullopt;
    if (kind == "full") {
        request.kind = SettledRefreshKind::full_panel;
        request.region = whole_panel();
    } else if (kind == "full-region-endpoint" || kind == "mono-quality-region") {
        std::int64_t x{};
        std::int64_t y{};
        std::int64_t width{};
        std::int64_t height{};
        if (!(input >> x >> y >> width >> height) ||
            x < 0 || y < 0 || width <= 0 || height <= 0 ||
            x > INT32_MAX || y > INT32_MAX ||
            width > INT32_MAX || height > INT32_MAX) {
            return std::nullopt;
        }
        request.kind = kind == "full-region-endpoint"
            ? SettledRefreshKind::full_panel_region_endpoint
            : SettledRefreshKind::mono_quality_region;
        request.region = {static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                          static_cast<std::int32_t>(width),
                          static_cast<std::int32_t>(height)};
    } else {
        return std::nullopt;
    }
    std::string extra;
    if (input >> extra) return std::nullopt;
    if (!valid_settled_refresh_request(request)) return std::nullopt;
    return request;
}

bool damage_intersects_region(std::span<const Rect> damage,
                              const Rect& region) noexcept {
    if (region.empty()) return false;
    const auto region_right = static_cast<std::int64_t>(region.x) + region.width;
    const auto region_bottom = static_cast<std::int64_t>(region.y) + region.height;
    for (const auto& candidate : damage) {
        if (candidate.empty()) continue;
        const auto right = static_cast<std::int64_t>(candidate.x) + candidate.width;
        const auto bottom = static_cast<std::int64_t>(candidate.y) + candidate.height;
        // Strict inequalities are intentional: rectangles sharing only an
        // edge do not change a pixel inside the requested clean region.
        if (candidate.x < region_right && region.x < right &&
            candidate.y < region_bottom && region.y < bottom) {
            return true;
        }
    }
    return false;
}

bool completed_full_refresh_subsumes_settled_request(
    SettledRefreshKind kind, std::uint64_t requested_at_ns,
    std::uint64_t frame_activity_ns,
    std::uint64_t full_refresh_enqueued_ns) noexcept {
    if ((kind != SettledRefreshKind::full_panel &&
         kind != SettledRefreshKind::full_panel_region_endpoint) ||
        full_refresh_enqueued_ns == 0) {
        return false;
    }
    // The picker publishes its full-region endpoint before mutating the
    // WindowManager surface. A clean which was merely newer than that request
    // can still contain the old screen; require proof that a real RGB change
    // inside the sheet reached the host first.
    if (kind == SettledRefreshKind::full_panel_region_endpoint &&
        frame_activity_ns == 0) {
        return false;
    }
    return full_refresh_enqueued_ns >= requested_at_ns &&
           full_refresh_enqueued_ns >= frame_activity_ns;
}

bool startup_clean_subsumes_home_refresh(
    SettledRefreshKind kind, std::uint64_t now_ns,
    std::uint64_t current_content_activity_ns,
    std::uint64_t startup_clean_completed_ns,
    std::uint64_t startup_content_activity_ns,
    std::uint64_t grace_ns) noexcept {
    if (kind != SettledRefreshKind::full_panel || now_ns == 0 ||
        startup_clean_completed_ns == 0 || now_ns < startup_clean_completed_ns ||
        now_ns - startup_clean_completed_ns > grace_ns) {
        return false;
    }
    return current_content_activity_ns == startup_content_activity_ns;
}

bool settled_refresh_waits_for_terminal_owner(
    bool motion_active, bool deferred_refresh_active,
    bool animation_probe_pending, bool exact_cleanup_pending,
    bool activity_cleanup_due, bool reader_cleanup_due) noexcept {
    return motion_active || deferred_refresh_active ||
        animation_probe_pending || exact_cleanup_pending ||
        activity_cleanup_due || reader_cleanup_due;
}

} // namespace rm::android
