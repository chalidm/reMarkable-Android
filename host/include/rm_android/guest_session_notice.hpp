// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace rm::android::session {

// An ephemeral session generation, never a device identifier. Shared with
// NavigationGuidePolicy in E-Ink Center; only sessiond may publish it.
inline bool valid_guest_session_id(std::string_view id) {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return false;
        } else if (!((id[i] >= '0' && id[i] <= '9') ||
                     (id[i] >= 'a' && id[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

inline bool active_guest_session_notice(std::string_view value) {
    return value.substr(0, 8) == "android " &&
           valid_guest_session_id(value.substr(8));
}

inline std::string guest_session_notice(bool ready, std::string_view previous,
                                        std::string_view fresh_id) {
    if (!ready) return "inactive";
    // A broker restart must not create a new user session.
    if (active_guest_session_notice(previous)) return std::string(previous);
    if (!valid_guest_session_id(fresh_id)) return "inactive";
    return "android " + std::string(fresh_id);
}

// Cumulative jiffies from the aggregate "cpu" line of /proc/stat. Idle counts
// iowait too: a core that waits for storage is free for the guest's UI.
struct CpuSample {
    std::uint64_t idle{0};
    std::uint64_t total{0};
};

inline std::optional<CpuSample> parse_cpu_sample(std::string_view line) {
    if (line.substr(0, 4) != "cpu ") return std::nullopt;
    CpuSample sample;
    std::size_t field = 0;
    std::size_t position = 4;
    while (position < line.size()) {
        while (position < line.size() && line[position] == ' ') ++position;
        if (position >= line.size()) break;
        std::uint64_t value = 0;
        std::size_t digits = 0;
        while (position < line.size() && line[position] >= '0' && line[position] <= '9') {
            if (value > (UINT64_MAX - 9) / 10) return std::nullopt;
            value = value * 10 + static_cast<std::uint64_t>(line[position] - '0');
            ++position;
            ++digits;
        }
        if (digits == 0 || (position < line.size() && line[position] != ' '))
            return std::nullopt;
        // user nice system idle iowait irq softirq steal; guest time is
        // already included in user and nice, so stop before it.
        if (field < 8) {
            sample.total += value;
            if (field == 3 || field == 4) sample.idle += value;
        }
        ++field;
    }
    if (field < 4 || sample.total == 0) return std::nullopt;
    return sample;
}

// Holds a new guest session back until the guest's start-up burst has passed.
// The notice opens E-Ink Center's navigation guide, a full-screen software
// render on the Move. Published as soon as the startup screen came down on a
// first boot, it competed with SystemUI for two saturated cores. Wait for one
// window of at least half the CPU time idle, and never longer than the limit,
// so the guide still appears on a tablet that stays busy.
class GuestSettleGate {
public:
    static constexpr std::uint64_t window_ms = 2000;
    static constexpr std::uint64_t idle_percent = 50;
    static constexpr std::uint64_t limit_ms = 90000;

    void reset() {
        waiting_ = false;
        settled_ = false;
        have_window_ = false;
    }

    // Called on every broker tick while the guest is otherwise ready.
    bool settled(std::optional<CpuSample> sample, std::uint64_t now_ms) {
        if (settled_) return true;
        if (!waiting_) {
            waiting_ = true;
            since_ms_ = now_ms;
            have_window_ = false;
        }
        if (now_ms - since_ms_ >= limit_ms) return settle(false);
        // Without a CPU reading there is nothing to wait for.
        if (!sample) return settle(false);
        if (!have_window_ || sample->total < window_.total || sample->idle < window_.idle) {
            restart_window(*sample, now_ms);
            return false;
        }
        if (now_ms - window_ms_ < window_ms) return false;
        const std::uint64_t total = sample->total - window_.total;
        const std::uint64_t idle = sample->idle - window_.idle;
        if (total > 0 && idle * 100 >= total * idle_percent) return settle(true);
        restart_window(*sample, now_ms);
        return false;
    }

    std::uint64_t waited_ms(std::uint64_t now_ms) const {
        return waiting_ ? now_ms - since_ms_ : 0;
    }
    bool settled_by_idle() const { return settled_ && by_idle_; }

private:
    bool settle(bool by_idle) {
        settled_ = true;
        by_idle_ = by_idle;
        return true;
    }
    void restart_window(CpuSample sample, std::uint64_t now_ms) {
        window_ = sample;
        window_ms_ = now_ms;
        have_window_ = true;
    }

    bool waiting_{false};
    bool settled_{false};
    bool by_idle_{false};
    bool have_window_{false};
    std::uint64_t since_ms_{0};
    std::uint64_t window_ms_{0};
    CpuSample window_{};
};

} // namespace rm::android::session
