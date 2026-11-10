// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace rm::android::unlock {

struct Request { int pid; std::uint64_t not_after; };

// Read request metadata only. Never read a password socket, keyring, PIN,
// pincode-rs output or the owner's configuration. Ignore unknown systemd keys.
inline std::optional<Request> homekey_request(std::string_view contents,
                                             std::uint64_t monotonic_us) {
    if (contents.size() > 8192 || contents.find('\0') != contents.npos) return {};
    bool section = false, id_seen = false, pid_seen = false, expiry_seen = false;
    bool correct_id = false;
    Request result{0, 0};
    std::istringstream lines{std::string(contents)};
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.front() == '[') { section = line == "[Ask]"; continue; }
        if (!section) continue;
        const auto equal = line.find('=');
        if (equal == std::string::npos) continue;
        const auto key = line.substr(0, equal);
        const auto value = line.substr(equal + 1);
        if (key == "Id") {
            if (id_seen) return {};
            id_seen = true; correct_id = value == "homekey";
        } else if (key == "PID") {
            if (pid_seen) return {};
            pid_seen = true;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result.pid);
            if (error != std::errc{} || end != value.data() + value.size() || result.pid <= 1) return {};
        } else if (key == "NotAfter") {
            if (expiry_seen) return {};
            expiry_seen = true;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result.not_after);
            if (error != std::errc{} || end != value.data() + value.size()) return {};
        }
    }
    if (!correct_id || !pid_seen || (result.not_after && result.not_after <= monotonic_us)) return {};
    return result;
}

// Match the actual dm-crypt block device, not an empty /home directory, a bind
// mount, a marker file, or merely homecryptor having started.
inline bool encrypted_home_mounted(std::string_view mountinfo, unsigned major, unsigned minor) {
    std::istringstream lines{std::string(mountinfo)};
    std::string line;
    const auto expected = std::to_string(major) + ":" + std::to_string(minor);
    bool found = false;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string id, parent, device, root, target, options, field, type, source, super;
        if (!(fields >> id >> parent >> device >> root >> target >> options)) continue;
        if (target != "/home") continue;
        // More than one mount over /home is ambiguous: do not pick a hidden lower mount.
        if (found || device != expected || root != "/") return false;
        while (fields >> field && field != "-") {}
        if (field != "-" || !(fields >> type >> source >> super)) return false;
        if (type != "ext4" || ("," + options + ",").find(",rw,") == std::string::npos
            || ("," + super + ",").find(",rw,") == std::string::npos) return false;
        found = true;
    }
    return found;
}

enum class Action { wait, start_stock_ui, stop_stock_ui, ready, fail };
struct Observation {
    bool home_ready{};
    bool homekey_pending{};
    bool cryptor_failed{};
    bool ui_owned{};
    bool ui_failed{};
    bool ui_stopped_cleanly{};
};
inline Action decide(const Observation& o) {
    // A mount alone never authorizes overlapping display/input owners.
    if (o.cryptor_failed || o.ui_failed) return Action::fail;
    if (o.home_ready) {
        if (o.ui_owned && !o.ui_stopped_cleanly) return Action::stop_stock_ui;
        return Action::ready;
    }
    if (o.homekey_pending && !o.ui_owned) return Action::start_stock_ui;
    return Action::wait;
}

} // namespace rm::android::unlock
