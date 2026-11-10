// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/cpu_boost.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>

namespace rm::android {
namespace {

std::optional<std::int64_t> read_integer(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::int64_t value{};
    if (!(input >> value)) return std::nullopt;
    return value;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input) return {};
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

bool write_integer(const std::string& path, std::int64_t value) {
    std::ofstream output(path, std::ios::out | std::ios::trunc);
    output << value << '\n';
    return static_cast<bool>(output);
}

} // namespace

CpuBoostController::CpuBoostController(CpuBoostConfig config) : config_(std::move(config)) {}

CpuBoostController::~CpuBoostController() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        restore_locked();
        ++generation_;
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool CpuBoostController::initialize(std::string& error) {
    std::lock_guard lock(mutex_);
    if (initialized_) return true;
    std::error_code failure;
    const std::filesystem::path root(config_.cpufreq_root);
    if (!std::filesystem::is_directory(root, failure)) {
        error = "CPU frequency policy directory is unavailable";
        return false;
    }
    std::vector<std::filesystem::path> directories;
    for (const auto& entry : std::filesystem::directory_iterator(root, failure)) {
        if (failure) break;
        if (entry.is_directory() && entry.path().filename().string().starts_with("policy"))
            directories.push_back(entry.path());
    }
    std::sort(directories.begin(), directories.end());
    for (const auto& directory : directories) {
        const auto baseline = read_integer(directory / "scaling_min_freq");
        const auto maximum = read_integer(directory / "scaling_max_freq");
        if (!baseline || !maximum || *baseline <= 0 || *maximum < *baseline) continue;
        std::int64_t target = 0;
        std::istringstream frequencies(read_text(directory / "scaling_available_frequencies"));
        std::int64_t candidate{};
        while (frequencies >> candidate) {
            if (candidate >= *baseline && candidate <= *maximum)
                target = std::max(target, candidate);
        }
        if (target <= 0) target = *maximum;
        policies_.push_back({(directory / "scaling_min_freq").string(), *baseline, target});
    }
    if (failure || policies_.empty()) {
        policies_.clear();
        error = "no writable CPU frequency policy was discovered";
        return false;
    }
    initialized_ = true;
    worker_ = std::thread([this] { run(); });
    return true;
}

bool CpuBoostController::thermally_safe() const {
    std::error_code failure;
    const std::filesystem::path root(config_.thermal_root);
    if (!std::filesystem::is_directory(root, failure)) return true;
    for (const auto& entry : std::filesystem::directory_iterator(root, failure)) {
        if (failure) return false;
        if (!entry.is_directory() ||
            !entry.path().filename().string().starts_with("thermal_zone")) continue;
        auto type = read_text(entry.path() / "type");
        std::transform(type.begin(), type.end(), type.begin(), [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
        if (type.find("cpu") == std::string::npos && type.find("soc") == std::string::npos)
            continue;
        const auto temperature = read_integer(entry.path() / "temp");
        if (temperature && *temperature >= config_.thermal_limit_millicelsius) return false;
    }
    return !failure;
}

bool CpuBoostController::apply_locked(std::string& error) {
    std::size_t applied = 0;
    for (const auto& policy : policies_) {
        if (!write_integer(policy.minimum_path, policy.target)) {
            error = "cannot raise CPU minimum frequency at " + policy.minimum_path;
            for (std::size_t index = 0; index < applied; ++index)
                static_cast<void>(write_integer(policies_[index].minimum_path,
                                                policies_[index].baseline));
            return false;
        }
        ++applied;
    }
    active_ = true;
    return true;
}

void CpuBoostController::restore_locked() noexcept {
    if (!active_) return;
    for (const auto& policy : policies_)
        static_cast<void>(write_integer(policy.minimum_path, policy.baseline));
    active_ = false;
    ++restored_;
}

bool CpuBoostController::boost(std::uint32_t duration_ms, std::string& error) {
    duration_ms = std::clamp<std::uint32_t>(duration_ms, 1, config_.maximum_duration_ms);
    // Thermal reads do not need the controller lock and can touch several
    // sysfs files, so do them before entering the short critical section.
    const bool safe = thermally_safe();
    std::lock_guard lock(mutex_);
    if (!initialized_) {
        error = "CPU boost controller is unavailable";
        return false;
    }
    if (low_power_ || !interactive_ || !safe) {
        ++suppressed_;
        error = low_power_ ? "CPU boost suppressed by low-power mode"
                           : !interactive_ ? "CPU boost suppressed while non-interactive"
                                           : "CPU boost suppressed by thermal guard";
        return false;
    }
    if (!active_ && !apply_locked(error)) return false;
    const auto requested = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(duration_ms);
    if (requested > deadline_) deadline_ = requested;
    ++applied_;
    ++generation_;
    changed_.notify_all();
    return true;
}

void CpuBoostController::set_low_power(bool enabled) {
    std::lock_guard lock(mutex_);
    low_power_ = enabled;
    if (enabled) restore_locked();
    ++generation_;
    changed_.notify_all();
}

void CpuBoostController::set_interactive(bool enabled) {
    std::lock_guard lock(mutex_);
    interactive_ = enabled;
    if (!enabled) restore_locked();
    ++generation_;
    changed_.notify_all();
}

CpuBoostStatus CpuBoostController::status() const {
    std::lock_guard lock(mutex_);
    std::int64_t target{};
    for (const auto& policy : policies_) target = std::max(target, policy.target);
    return {initialized_, active_, low_power_, interactive_, applied_, suppressed_, restored_, target};
}

void CpuBoostController::run() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        changed_.wait(lock, [&] { return stopping_ || active_; });
        if (stopping_) break;
        const auto generation = generation_;
        const auto deadline = deadline_;
        if (changed_.wait_until(lock, deadline, [&] {
                return stopping_ || !active_ || generation_ != generation;
            })) continue;
        restore_locked();
    }
}

} // namespace rm::android
