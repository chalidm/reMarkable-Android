// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <span>
#include <vector>
#include <string_view>
#include <sys/types.h>

namespace rm::android {

// Android automatically publishes names for the vendor-reserved 2900 range
// as oem_NNNN. The platform permission map grants these only to the signed
// packages that need each broker role.
constexpr gid_t kHostControlGroup = 2900;
constexpr gid_t kHostEinkGroup = 2901;
constexpr gid_t kHostPowerGroup = 2902;
constexpr gid_t kHostMetricsGroup = 2903;
constexpr gid_t kHostHalGroup = 2904;
constexpr gid_t kHostInkGroup = 2905;

struct LocalPeerIdentity {
    pid_t pid{};
    uid_t uid{};
    gid_t primary_gid{};
    bool same_pid_namespace{};
    std::vector<gid_t> supplementary_groups;
};

// SO_PEERCRED and SO_PEERGROUPS are captured by the kernel at connect time.
// Using both avoids trusting a caller-controlled request field or racing a
// later /proc credential change.
[[nodiscard]] bool read_local_peer_identity(
    int socket_fd, LocalPeerIdentity& identity) noexcept;
[[nodiscard]] bool local_peer_has_group(
    const LocalPeerIdentity& identity, gid_t group) noexcept;
[[nodiscard]] bool peer_pid_is_in_current_pid_namespace(pid_t pid) noexcept;
[[nodiscard]] bool authorize_local_uid(
    const LocalPeerIdentity& identity, uid_t expected_uid) noexcept;
[[nodiscard]] bool authorize_local_peer(
    const LocalPeerIdentity& identity,
    std::span<const gid_t> required_groups) noexcept;

[[nodiscard]] bool authorize_host_control_method(
    const LocalPeerIdentity& identity,
    std::string_view method) noexcept;

}  // namespace rm::android
