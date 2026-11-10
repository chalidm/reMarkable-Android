// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/sleep_protocol.hpp"

#include <charconv>
#include <limits>

namespace rm::android::sleep {
namespace {

std::string_view trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n'))
        value.remove_suffix(1);
    return value;
}

}  // namespace

std::optional<Message> parse_message(std::string_view wire) {
    wire = trim(wire);
    const std::string prefix = std::string(kProtocolPrefix) + " ";
    if (!wire.starts_with(prefix)) return std::nullopt;
    wire.remove_prefix(prefix.size());

    if (wire.starts_with("blockers ")) {
        wire.remove_prefix(sizeof("blockers ") - 1);
        if (wire.empty()) return std::nullopt;
        std::uint64_t parsed{};
        const auto [end, error] =
            std::from_chars(wire.data(), wire.data() + wire.size(), parsed, 10);
        if (error != std::errc{} || end != wire.data() + wire.size() ||
            parsed > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;
        return Message{MessageKind::blockers, static_cast<std::uint32_t>(parsed), false};
    }
    if (wire == "screen off") return Message{MessageKind::screen, 0, true};
    if (wire == "screen on") return Message{MessageKind::screen, 0, false};
    if (wire == "wake") return Message{MessageKind::wake, 0, false};
    if (wire == "prepare off") return Message{MessageKind::prepare, 0, true};
    if (wire == "prepare on") return Message{MessageKind::prepare, 0, false};
    return std::nullopt;
}

std::string blockers_message(std::uint32_t blockers) {
    return std::string(kProtocolPrefix) + " blockers " + std::to_string(blockers);
}

std::string screen_message(bool screen_off) {
    return std::string(kProtocolPrefix) + (screen_off ? " screen off" : " screen on");
}

std::string wake_message() {
    return std::string(kProtocolPrefix) + " wake";
}

Assessment assess(const Inputs& inputs) {
    Assessment result;
    if (!inputs.session_android) result.reason = BlockReason::wrong_session;
    else if (!inputs.screen_known) result.reason = BlockReason::screen_unknown;
    else if (!inputs.screen_heartbeat_fresh)
        result.reason = BlockReason::screen_heartbeat_stale;
    else if (!inputs.screen_off) result.reason = BlockReason::screen_on;
    else if (!inputs.guest_known) result.reason = BlockReason::guest_unknown;
    else if (!inputs.heartbeat_fresh) result.reason = BlockReason::guest_heartbeat_stale;
    else if (inputs.guest_blockers != 0) result.reason = BlockReason::guest_blocker;
    else if (inputs.inhibited) result.reason = BlockReason::inhibited;
    else {
        result.may_quiesce = true;
        if (!inputs.deep_sleep_enabled)
            result.reason = BlockReason::deep_sleep_disabled;
        else if (!inputs.suspend_events_ready)
            result.reason = BlockReason::suspend_events_unavailable;
        else if (!inputs.bridges_quiesced)
            result.reason = BlockReason::bridges_active;
        else if (!inputs.panel_ready)
            result.reason = BlockReason::panel_powered;
        else {
            result.may_suspend = true;
            result.reason = BlockReason::none;
        }
    }
    return result;
}

std::string_view block_reason_name(BlockReason reason) {
    switch (reason) {
        case BlockReason::none: return "none";
        case BlockReason::wrong_session: return "wrong-session";
        case BlockReason::screen_unknown: return "screen-unknown";
        case BlockReason::screen_heartbeat_stale: return "screen-heartbeat-stale";
        case BlockReason::screen_on: return "screen-on";
        case BlockReason::guest_unknown: return "guest-unknown";
        case BlockReason::guest_heartbeat_stale: return "guest-heartbeat-stale";
        case BlockReason::guest_blocker: return "guest-blocker";
        case BlockReason::inhibited: return "inhibited";
        case BlockReason::deep_sleep_disabled: return "deep-sleep-disabled";
        case BlockReason::suspend_events_unavailable: return "suspend-events-unavailable";
        case BlockReason::bridges_active: return "bridges-active";
        case BlockReason::panel_powered: return "panel-powered";
    }
    return "unknown";
}

}  // namespace rm::android::sleep
