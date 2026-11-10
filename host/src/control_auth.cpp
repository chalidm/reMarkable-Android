// SPDX-License-Identifier: GPL-3.0-or-later
#include "rm_android/control_auth.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <sys/socket.h>
#include <sys/stat.h>

namespace rm::android {
namespace {

enum Role : std::uint32_t {
    role_none = 0,
    role_eink = 1U << 0,
    role_power = 1U << 1,
    role_metrics = 1U << 2,
    role_hal = 1U << 3,
};

bool has_group(gid_t primary, std::span<const gid_t> supplementary,
               gid_t wanted) noexcept {
    if (primary == wanted) return true;
    for (const gid_t group : supplementary)
        if (group == wanted) return true;
    return false;
}

std::uint32_t roles_for_method(std::string_view method) noexcept {
    if (method == "display.getMetrics") return role_metrics;

    if (method == "power.setMode" || method == "power.boost" ||
        method == "power.getPerformanceStatus")
        return role_hal;

    if (method == "battery.get" || method == "wifi.scan" ||
        method == "wifi.connect" || method == "wifi.forget" ||
        method == "power.suspend" || method == "power.reboot" ||
        method == "power.rebootStock" || method == "power.off" ||
        method == "session.switchToStock" || method == "session.getXovi" || method == "session.setXovi" ||
        method == "session.status")
        return role_power;

    if (method == "wifi.status") return role_eink | role_power;
    if (method == "brightness.set") return role_eink | role_hal;
    if (method == "eink.fullRefresh" || method == "display.fullRefresh")
        return role_eink | role_power;

    constexpr std::array<std::string_view, 20> eink_methods{{
        "system.homeSettled",
        "eink.refreshRegion",
        "eink.getPolicy",
        "eink.setPolicy",
        "eink.getColorAdjustment",
        "eink.setColorAdjustment",
        "eink.getTuning",
        "display.getTuning",
        "eink.setTuning",
        "display.setTuning",
        "standby.show",
        "standby.clear",
        "standby.setImage",
        "standby.status",
        "standby.getImage",
        "standby.clearImage",
        "sleep.setScreen",
        "touch.getPalmRejection",
        "touch.setPalmRejection",
        "brightness.get",
    }};
    for (const auto candidate : eink_methods)
        if (method == candidate) return role_eink;
    if (method == "wifi.setEnabled") return role_eink;
    return role_none;
}

}  // namespace

bool read_local_peer_identity(int socket_fd,
                              LocalPeerIdentity& identity) noexcept {
    ucred credentials{};
    socklen_t credentials_length = sizeof(credentials);
    if (::getsockopt(socket_fd, SOL_SOCKET, SO_PEERCRED, &credentials,
                     &credentials_length) != 0 ||
        credentials_length != sizeof(credentials) || credentials.pid <= 0)
        return false;

    // Android currently assigns only a handful of permission groups. Keep a
    // hard ceiling so a compromised peer cannot make broker memory unbounded.
    std::array<gid_t, 256> groups{};
    socklen_t groups_length = sizeof(groups);
    if (::getsockopt(socket_fd, SOL_SOCKET, SO_PEERGROUPS, groups.data(),
                     &groups_length) != 0 ||
        groups_length % sizeof(gid_t) != 0 ||
        groups_length > sizeof(groups))
        return false;

    identity.pid = credentials.pid;
    identity.uid = credentials.uid;
    identity.primary_gid = credentials.gid;
    identity.same_pid_namespace =
        peer_pid_is_in_current_pid_namespace(credentials.pid);
    identity.supplementary_groups.assign(
        groups.begin(), groups.begin() + groups_length / sizeof(gid_t));
    return true;
}

bool peer_pid_is_in_current_pid_namespace(pid_t pid) noexcept {
    if (pid <= 0) return false;
    struct stat self_namespace {};
    struct stat peer_namespace {};
    char peer_path[64]{};
    const int length = std::snprintf(peer_path, sizeof(peer_path),
                                     "/proc/%ld/ns/pid",
                                     static_cast<long>(pid));
    if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(peer_path) ||
        ::stat("/proc/self/ns/pid", &self_namespace) != 0 ||
        ::stat(peer_path, &peer_namespace) != 0)
        return false;
    return self_namespace.st_dev == peer_namespace.st_dev &&
           self_namespace.st_ino == peer_namespace.st_ino;
}

bool local_peer_has_group(const LocalPeerIdentity& identity,
                          gid_t group) noexcept {
    return has_group(identity.primary_gid, identity.supplementary_groups, group);
}

bool authorize_local_uid(const LocalPeerIdentity& identity,
                         uid_t expected_uid) noexcept {
    if (identity.uid == expected_uid) return true;
    // With no user namespace, Android root arrives as host UID 0. It must not
    // gain the authority of a real host-root helper merely by compromising the
    // guest. PID namespaces are kernel-owned and fixed at process creation.
    return identity.uid == 0 && identity.same_pid_namespace;
}

bool authorize_local_peer(const LocalPeerIdentity& identity,
                          std::span<const gid_t> required_groups) noexcept {
    if (identity.uid == 0) return identity.same_pid_namespace;
    for (const gid_t group : required_groups)
        if (!local_peer_has_group(identity, group)) return false;
    return true;
}

bool authorize_host_control_method(
    const LocalPeerIdentity& identity,
    std::string_view method) noexcept {
    if (identity.uid == 0) return identity.same_pid_namespace;
    if (!has_group(identity.primary_gid, identity.supplementary_groups,
                   kHostControlGroup))
        return false;

    const std::uint32_t required = roles_for_method(method);
    if (required == role_none) return false;

    std::uint32_t held = role_none;
    if (has_group(identity.primary_gid, identity.supplementary_groups,
                  kHostEinkGroup))
        held |= role_eink;
    if (has_group(identity.primary_gid, identity.supplementary_groups,
                  kHostPowerGroup))
        held |= role_power;
    if (has_group(identity.primary_gid, identity.supplementary_groups,
                  kHostMetricsGroup))
        held |= role_metrics;
    if (has_group(identity.primary_gid, identity.supplementary_groups,
                  kHostHalGroup))
        held |= role_hal;

    // Existing data images may retain old packages under android.uid.system.
    // Shared-UID permission GIDs are a union across every package using that
    // UID, so they cannot securely identify an app. Permit UID 1000 only in
    // the narrowly configured native HAL role; signed apps must run under the
    // unique app UIDs used by clean Android 13 installs.
    if (identity.uid == 1000) held &= role_hal;
    return (held & required) != 0;
}

}  // namespace rm::android
