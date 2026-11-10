// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace rm::android::sleep {

inline constexpr std::string_view kProtocolPrefix{"rm-sleep-v1"};

enum class MessageKind {
    blockers,
    screen,
    wake,
    prepare,
};

struct Message {
    MessageKind kind{MessageKind::blockers};
    std::uint32_t blockers{};
    bool screen_off{};
};

std::optional<Message> parse_message(std::string_view wire);
std::string blockers_message(std::uint32_t blockers);
std::string screen_message(bool screen_off);
std::string wake_message();

enum class BlockReason {
    none,
    wrong_session,
    screen_unknown,
    screen_heartbeat_stale,
    screen_on,
    guest_unknown,
    guest_heartbeat_stale,
    guest_blocker,
    inhibited,
    deep_sleep_disabled,
    suspend_events_unavailable,
    bridges_active,
    panel_powered,
};

struct Inputs {
    bool session_android{};
    bool screen_known{};
    bool screen_heartbeat_fresh{};
    bool screen_off{};
    bool guest_known{};
    bool heartbeat_fresh{};
    std::uint32_t guest_blockers{};
    bool inhibited{};
    bool deep_sleep_enabled{};
    bool suspend_events_ready{};
    bool bridges_quiesced{};
    bool panel_ready{};
};

struct Assessment {
    bool may_quiesce{};
    bool may_suspend{};
    BlockReason reason{BlockReason::none};
};

Assessment assess(const Inputs& inputs);
std::string_view block_reason_name(BlockReason reason);

}  // namespace rm::android::sleep
