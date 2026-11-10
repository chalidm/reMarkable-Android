// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rm::android {

struct CpuBoostConfig {
    std::string cpufreq_root{"/sys/devices/system/cpu/cpufreq"};
    std::string thermal_root{"/sys/class/thermal"};
    std::int64_t thermal_limit_millicelsius{70'000};
    std::uint32_t maximum_duration_ms{1'500};
};

struct CpuBoostStatus {
    bool available{};
    bool active{};
    bool low_power{};
    bool interactive{true};
    std::uint64_t applied{};
    std::uint64_t suppressed{};
    std::uint64_t restored{};
    std::int64_t target_frequency{};
};

// Short, thermal-aware minimum-frequency boosts for framework interaction and
// launch hints. It never changes governors or maximum frequencies and always
// restores the exact per-policy values observed during initialization.
class CpuBoostController {
public:
    explicit CpuBoostController(CpuBoostConfig config = {});
    ~CpuBoostController();
    CpuBoostController(const CpuBoostController&) = delete;
    CpuBoostController& operator=(const CpuBoostController&) = delete;

    bool initialize(std::string& error);
    bool boost(std::uint32_t duration_ms, std::string& error);
    void set_low_power(bool enabled);
    void set_interactive(bool enabled);
    [[nodiscard]] CpuBoostStatus status() const;

private:
    struct Policy {
        std::string minimum_path;
        std::int64_t baseline{};
        std::int64_t target{};
    };

    [[nodiscard]] bool thermally_safe() const;
    bool apply_locked(std::string& error);
    void restore_locked() noexcept;
    void run();

    CpuBoostConfig config_;
    std::vector<Policy> policies_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::thread worker_;
    std::chrono::steady_clock::time_point deadline_{};
    bool initialized_{};
    bool active_{};
    bool low_power_{};
    bool interactive_{true};
    bool stopping_{};
    std::uint64_t generation_{};
    std::uint64_t applied_{};
    std::uint64_t suppressed_{};
    std::uint64_t restored_{};
};

} // namespace rm::android
