// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/activity_refresh.hpp"
#include "rm_android/cpu_boost.hpp"
#include "rm_android/color_adjustment.hpp"
#include "rm_android/control_auth.hpp"
#include "rm_android/display_policy.hpp"
#include "rm_android/display_tuning.hpp"
#include "rm_android/frame_protocol.hpp"
#include "rm_android/json_rpc.hpp"
#include "rm_android/sleep_protocol.hpp"
#include "rm_android/standby_image.hpp"
#include "rm_android/settled_refresh.hpp"
#include "rm_android/xovi_session.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t stop_requested = 0;
void request_stop(int) { stop_requested = 1; }

struct Options {
    std::string socket{"/run/remarkable-android-guest/control.sock"};
    // Ferrari default. Startup resolves the real Battery-class provider when
    // this path is absent (Chiappa exposes max77818_battery).
    std::string power_supply{"/sys/class/power_supply/max1726x_battery"};
    std::string display_pid{"/run/remarkable-android/displayd.pid"};
    std::string wpa_cli{"/usr/sbin/wpa_cli"};
    std::string wifi_interface{"wlan0"};
    // The Awinic AW99703 frontlight; 0..2047 on the Paper Pro.
    std::string backlight{"/sys/class/backlight/rm_frontlight"};
    std::string display_mode_file{"/run/remarkable-android-guest/display-mode"};
    std::string display_color_file{
        "/run/remarkable-android/display-color-adjustment"};
    std::string display_tuning_file{"/run/remarkable-android/display-tuning"};
    // displayd publishes this atomically. Keep it behind the existing control
    // broker instead of exposing another host directory to the guest.
    std::string display_metrics_file{
        "/run/remarkable-android/display-metrics.json"};
    // Atomic request descriptor read by displayd when it receives SIGHUP.
    // Keeping geometry out of the signal preserves the existing signal-safe
    // wakeup while allowing an overlay to request a bounded clean waveform.
    std::string settled_refresh_request{
        "/run/remarkable-android/settled-refresh-request"};
    // Current-container marker written only by the trusted E-Ink Center after
    // InkLauncher reports that its loaded, focused Home frame is quiet.
    std::string home_settled_file{
        "/run/remarkable-android/home-settled"};
    std::string standby_request{"/run/remarkable-android/standby-request"};
    // Move-only lifecycle latch. The native Power HAL creates it before
    // Android proceeds with screen-off composition; displayd freezes its
    // panel-authoritative standby shadow before accepting the following frame.
    std::string standby_freeze{
        "/run/remarkable-android/standby-base-frozen"};
    std::string sleep_control{"/run/remarkable-android-guest/sleep-control.sock"};
    // User-selected artwork is state, not an image asset. /var/lib has a
    // tmpfs-backed upper layer on this host and silently loses runtime writes
    // at reboot, so keep the authoritative frame on encrypted /home.
    std::string standby_image{
        "/home/root/.local/share/remarkable-android/standby.raw"};
    // One-time compatibility source for installations that still hold the
    // frame at the old, volatile location. It is removed after a durable
    // promotion.
    std::string legacy_standby_image{"/var/lib/remarkable-android/standby.raw"};
    // Fixed drop location the guest writes its rendered standby frame to. The
    // daemon never takes a path from the container, so this is a constant on
    // both sides rather than an RPC parameter.
    std::string standby_upload{
        "/var/lib/remarkable-android/data/android-data/data/"
        "com.remarkable.eink.center/files/standby.raw"};
    // Fixed return path used only long enough for E-Ink Center to build a
    // small thumbnail of an existing selection. No arbitrary guest path is
    // accepted over RPC.
    std::string standby_preview_upload{
        "/var/lib/remarkable-android/data/android-data/data/"
        "com.remarkable.eink.center/files/standby-preview.raw"};
    // The Elan controller's firmware palm rejection. Off by default: it also
    // discards soft fingertip contacts, which is what made light taps
    // unreliable. Re-enabled per app by the E-Ink Center for pen work.
    std::string touch_palm_reject{
        "/sys/devices/platform/soc@0/30800000.bus/30800000.spba-bus/30830000.spi"
        "/spi_master/spi1/spi1.1/elants_ktf/palm_reject"};
    std::string cpufreq_root{"/sys/devices/system/cpu/cpufreq"};
    std::string thermal_root{"/sys/class/thermal"};
    // Session-broker handshake (docs/SESSION_SWITCH.md): requests are handed
    // over as an edge-triggered file so this single-threaded loop never waits
    // on a transition that will tear the container down underneath it.
    std::string session_request{"/run/rm-session/request"};
    std::string session_state{"/run/rm-session/state"};
    // Optional owner-extension preference. It must survive a reboot, so it
    // lives on encrypted /home: the slot root is read-only and /var/lib is an
    // overlay backed by /var/volatile tmpfs.
    std::string xovi_preference{
        "/home/root/.local/share/remarkable-android/xovi-session-enabled"};
    std::string xovi_library{"/home/root/xovi/xovi.so"};
    std::string xovi_service_root{"/home/root/xovi/services/xochitl.service"};
    std::string xovi_status{"/run/rm-session/xovi-status"};
    std::string runc{"/usr/bin/runc"};
    std::string container{"rm-android"};
    bool allow_power{};
};

struct CommandResult { int status{-1}; std::string output; };

struct PeerAuthorization {
    rm::android::LocalPeerIdentity identity;
};

bool authenticate_control_peer(int client, PeerAuthorization& authorization) {
    if (!rm::android::read_local_peer_identity(client, authorization.identity))
        return false;
    constexpr std::array required{rm::android::kHostControlGroup};
    return rm::android::authorize_local_peer(authorization.identity, required);
}

bool bound_control_io(int client) {
    const timeval timeout{2, 0};
    return ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                        sizeof(timeout)) == 0 &&
           ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                        sizeof(timeout)) == 0;
}

CommandResult run_command(
    const std::vector<std::string>& arguments, std::string_view input = {},
    std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
    int input_pipe[2]{};
    int output_pipe[2]{};
    if (::pipe2(input_pipe, O_CLOEXEC) < 0 || ::pipe2(output_pipe, O_CLOEXEC) < 0)
        return {};
    const pid_t child = ::fork();
    if (child < 0) return {};
    if (child == 0) {
        ::dup2(input_pipe[0], STDIN_FILENO);
        ::dup2(output_pipe[1], STDOUT_FILENO);
        ::dup2(output_pipe[1], STDERR_FILENO);
        ::close(input_pipe[0]); ::close(input_pipe[1]);
        ::close(output_pipe[0]); ::close(output_pipe[1]);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        _exit(127);
    }
    ::close(input_pipe[0]);
    ::close(output_pipe[1]);
    std::size_t offset = 0;
    while (offset < input.size()) {
        const auto count = ::write(input_pipe[1], input.data() + offset, input.size() - offset);
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    ::close(input_pipe[1]);
    CommandResult result;
    std::array<char, 4096> buffer{};
    const int output_flags = ::fcntl(output_pipe[0], F_GETFL, 0);
    if (output_flags >= 0)
        static_cast<void>(::fcntl(output_pipe[0], F_SETFL, output_flags | O_NONBLOCK));
    auto drain_output = [&] {
        while (result.output.size() < 65536) {
            const auto remaining = 65536 - result.output.size();
            const auto count = ::read(output_pipe[0], buffer.data(),
                                      std::min(buffer.size(), remaining));
            if (count > 0) {
                result.output.append(buffer.data(), static_cast<std::size_t>(count));
                continue;
            }
            if (count < 0 && errno == EINTR) continue;
            break;
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int wait_status{};
    bool exited{};
    while (std::chrono::steady_clock::now() < deadline) {
        drain_output();
        const auto waited = ::waitpid(child, &wait_status, WNOHANG);
        if (waited == child) {
            exited = true;
            break;
        }
        if (waited < 0 && errno != EINTR) break;
        pollfd descriptor{output_pipe[0], POLLIN | POLLHUP, 0};
        const int ready = ::poll(&descriptor, 1, 20);
        if (ready < 0 && errno != EINTR) break;
    }
    if (!exited) {
        static_cast<void>(::kill(child, SIGTERM));
        const auto term_deadline = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(100);
        while (std::chrono::steady_clock::now() < term_deadline) {
            if (::waitpid(child, &wait_status, WNOHANG) == child) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!exited) {
            static_cast<void>(::kill(child, SIGKILL));
            while (::waitpid(child, &wait_status, 0) < 0 && errno == EINTR) {}
            exited = true;
        }
    }
    drain_output();
    ::close(output_pipe[0]);
    if (exited && WIFEXITED(wait_status))
        result.status = WEXITSTATUS(wait_status);
    return result;
}

std::vector<std::string> lines(std::string_view input) {
    std::vector<std::string> result;
    std::istringstream stream{std::string(input)};
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        result.push_back(line);
    }
    return result;
}

CommandResult wpa(const Options& options, std::initializer_list<std::string> arguments,
                  std::string_view input = {}) {
    std::vector<std::string> command{options.wpa_cli, "-i", options.wifi_interface};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return run_command(command, input);
}

std::string quote_wpa(std::string_view value) {
    std::string result{"\""};
    for (char character : value) {
        if (character == '\\' || character == '"') result.push_back('\\');
        result.push_back(character);
    }
    result.push_back('"');
    return result;
}

std::string wifi_scan(const rm::android::JsonRpcRequest& request, const Options& options) {
    using namespace rm::android;
    const auto trigger = wpa(options, {"scan"});
    if (trigger.status != 0 || trigger.output.find("OK") == std::string::npos)
        return json_rpc_error(request, -32020, "Wi-Fi scan request failed");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const auto scan = wpa(options, {"scan_results"});
    if (scan.status != 0) return json_rpc_error(request, -32020, "Wi-Fi scan results unavailable");
    std::string networks{"{\"networks\":["};
    bool first = true;
    for (const auto& line : lines(scan.output)) {
        if (line.starts_with("bssid") || line.empty()) continue;
        std::array<std::string, 5> fields{};
        std::size_t begin = 0;
        bool valid = true;
        for (std::size_t i = 0; i < 4; ++i) {
            const auto tab = line.find('\t', begin);
            if (tab == std::string::npos) { valid = false; break; }
            fields[i] = line.substr(begin, tab - begin);
            begin = tab + 1;
        }
        if (!valid) continue;
        fields[4] = line.substr(begin);
        if (!first) networks.push_back(',');
        first = false;
        networks += "{\"bssid\":\"" + json_escape(fields[0]) + "\",\"frequency\":" +
                    fields[1] + ",\"signal\":" + fields[2] + ",\"flags\":\"" +
                    json_escape(fields[3]) + "\",\"ssid\":\"" + json_escape(fields[4]) + "\"}";
    }
    networks += "]}";
    return json_rpc_result(request, networks);
}

std::string wifi_status(const rm::android::JsonRpcRequest& request, const Options& options) {
    using namespace rm::android;
    const auto status = wpa(options, {"status"});
    if (status.status != 0) return json_rpc_error(request, -32020, "Wi-Fi status unavailable");
    std::string result{"{"};
    bool first = true;
    for (const auto& line : lines(status.output)) {
        const auto separator = line.find('=');
        if (separator == std::string::npos) continue;
        if (!first) result.push_back(',');
        first = false;
        result += "\"" + json_escape(line.substr(0, separator)) + "\":\"" +
                  json_escape(line.substr(separator + 1)) + "\"";
    }
    result.push_back('}');
    return json_rpc_result(request, result);
}

std::string wifi_connect(const rm::android::JsonRpcRequest& request, const Options& options) {
    using namespace rm::android;
    const auto ssid = json_string_field(request.raw, "ssid");
    const auto passphrase = json_string_field(request.raw, "passphrase");
    if (!ssid || ssid->empty() || ssid->size() > 32 || !passphrase ||
        passphrase->size() < 8 || passphrase->size() > 63)
        return json_rpc_error(request, -32602, "SSID and an 8-63 character passphrase are required");
    for (unsigned char character : *ssid + *passphrase) {
        if (character < 0x20 || character == 0x7f)
            return json_rpc_error(request, -32602, "control characters are not allowed in Wi-Fi credentials");
    }
    const auto added = wpa(options, {"add_network"});
    std::optional<std::int64_t> network_id;
    for (const auto& line : lines(added.output)) {
        try {
            std::size_t consumed{};
            const auto candidate = std::stoll(line, &consumed);
            if (consumed == line.size() && candidate >= 0 && candidate <= 4096) network_id = candidate;
        } catch (...) { }
    }
    if (added.status != 0 || !network_id)
        return json_rpc_error(request, -32021, "could not allocate Wi-Fi network");
    const auto id = std::to_string(*network_id);
    const std::string commands = "set_network " + id + " ssid " + quote_wpa(*ssid) +
        "\nset_network " + id + " psk " + quote_wpa(*passphrase) +
        "\nenable_network " + id + "\nselect_network " + id + "\nsave_config\nquit\n";
    const auto result = wpa(options, {}, commands);
    // Never copy command output into the response: interactive wpa_cli may echo secrets.
    if (result.status != 0 || result.output.find("FAIL") != std::string::npos) {
        static_cast<void>(wpa(options, {"remove_network", id}));
        return json_rpc_error(request, -32021, "Wi-Fi connection setup failed");
    }
    return json_rpc_result(request, "{\"networkId\":" + id + ",\"accepted\":true}");
}

std::string wifi_forget(const rm::android::JsonRpcRequest& request, const Options& options) {
    using namespace rm::android;
    const auto network = json_integer_field(request.raw, "networkId");
    if (!network || *network < 0 || *network > 4096)
        return json_rpc_error(request, -32602, "valid networkId is required");
    const auto result = wpa(options, {"remove_network", std::to_string(*network)});
    if (result.status != 0 || result.output.find("OK") == std::string::npos)
        return json_rpc_error(request, -32022, "could not forget Wi-Fi network");
    static_cast<void>(wpa(options, {"save_config"}));
    return json_rpc_result(request, "{\"forgotten\":true}");
}

// On/off for a radio the host owns. Disabling all networks parks the host's
// wpa_supplicant in INACTIVE; enabling and reconnecting brings it back. While
// Android runs, the Wi-Fi PHY lives in the container's network namespace
// (wifi-handoff), so there is nothing here for this call to act on and E-Ink
// Center does not use it.
std::string wifi_set_enabled(const rm::android::JsonRpcRequest& request, const Options& options) {
    using namespace rm::android;
    const auto enabled = json_integer_field(request.raw, "enabled");
    if (!enabled) return json_rpc_error(request, -32602, "enabled (0 or 1) is required");
    CommandResult result;
    if (*enabled != 0) {
        static_cast<void>(wpa(options, {"enable_network", "all"}));
        result = wpa(options, {"reconnect"});
    } else {
        static_cast<void>(wpa(options, {"disconnect"}));
        result = wpa(options, {"disable_network", "all"});
    }
    if (result.status != 0 || result.output.find("OK") == std::string::npos)
        return json_rpc_error(request, -32023, "Wi-Fi toggle failed");
    return json_rpc_result(request,
        std::string("{\"enabled\":") + (*enabled != 0 ? "true" : "false") + "}");
}

std::optional<std::string> read_one_line(const std::string& path) {
    std::ifstream input(path);
    std::string value;
    if (!input || !std::getline(input, value)) return std::nullopt;
    return value;
}

std::string resolve_battery_supply(const std::string& configured) {
    const auto usable = [](const std::filesystem::path& path) {
        return read_one_line((path / "type").string()).value_or("") == "Battery" &&
               std::filesystem::is_regular_file(path / "capacity") &&
               std::filesystem::is_regular_file(path / "status");
    };
    if (usable(configured)) return configured;
    const std::filesystem::path root{"/sys/class/power_supply"};
    std::error_code failure;
    std::vector<std::string> candidates;
    for (std::filesystem::directory_iterator entry(root, failure), end;
         !failure && entry != end; entry.increment(failure)) {
        if (usable(entry->path())) candidates.push_back(entry->path().string());
    }
    std::sort(candidates.begin(), candidates.end());
    return candidates.empty() ? configured : candidates.front();
}

std::string resolve_palm_reject(const std::string& configured) {
    if (std::filesystem::exists(configured)) return configured;
    static constexpr const char* alternatives[] = {
        "/sys/devices/platform/soc@0/44000000.bus/44360000.spi/spi_master/"
        "spi0/spi0.0/elants_ktf/palm_reject",
    };
    for (const char* candidate : alternatives)
        if (std::filesystem::exists(candidate)) return candidate;
    return configured;
}

std::string read_text_file(const std::string& path) {
    std::ifstream input(path);
    if (!input) return {};
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::optional<std::string> read_bounded_json_object(const std::string& path,
                                                    std::size_t maximum_bytes) {
    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input) return std::nullopt;
    std::string value(maximum_bytes + 1U, '\0');
    input.read(value.data(), static_cast<std::streamsize>(value.size()));
    value.resize(static_cast<std::size_t>(input.gcount()));
    if (value.empty() || value.size() > maximum_bytes) return std::nullopt;
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    std::size_t begin = 0;
    while (begin < value.size() &&
           std::isspace(static_cast<unsigned char>(value[begin])))
        ++begin;
    if (begin == value.size() || value[begin] != '{' || value.back() != '}')
        return std::nullopt;
    if (begin != 0) value.erase(0, begin);
    return value;
}

struct XoviStatus {
    std::string result{"unknown"};
    std::string detail;
};

XoviStatus read_xovi_status(const std::string& path) {
    std::ifstream input(path);
    XoviStatus status;
    if (!input || !std::getline(input, status.result) || status.result.empty())
        status.result = "unknown";
    static_cast<void>(std::getline(input, status.detail));
    return status;
}

std::optional<std::int64_t> read_integer_file(const std::string& path) {
    const auto text = read_one_line(path);
    if (!text) return std::nullopt;
    try {
        std::size_t consumed{};
        const auto value = std::stoll(*text, &consumed);
        if (consumed == 0) return std::nullopt;
        return value;
    } catch (...) {
        return std::nullopt;
    }
}

bool write_text_file(const std::string& path, const std::string& text) {
    std::ofstream output(path, std::ios::out | std::ios::trunc);
    output << text;
    return static_cast<bool>(output);
}

bool write_text_file_atomic(const std::string& path, const std::string& text) {
    const std::string temporary = path + ".tmp";
    std::error_code failure;
    std::filesystem::remove(temporary, failure);
    if (!write_text_file(temporary, text)) {
        std::filesystem::remove(temporary, failure);
        return false;
    }
    std::filesystem::rename(temporary, path, failure);
    if (failure) {
        std::filesystem::remove(temporary, failure);
        return false;
    }
    return true;
}

bool set_standby_base_freeze(const Options& options, bool frozen) {
    if constexpr (rm::android::kRequiresFrozenStandbyBase) {
        std::error_code failure;
        if (frozen) {
            if (std::filesystem::exists(options.standby_freeze, failure) && !failure)
                return true;
            failure.clear();
            return write_text_file_atomic(options.standby_freeze, "frozen\n");
        }
        const bool removed = std::filesystem::remove(options.standby_freeze, failure);
        return !failure && (removed ||
            !std::filesystem::exists(options.standby_freeze, failure));
    }
    static_cast<void>(options);
    static_cast<void>(frozen);
    return true;
}

constexpr std::size_t standby_frame_bytes() {
    return static_cast<std::size_t>(rm::android::kDisplayStride) *
           rm::android::kDisplayHeight;
}

void migrate_legacy_standby_image(const Options& options) {
    if (options.legacy_standby_image == options.standby_image ||
        rm::android::standby_frame_has_exact_size(
            options.standby_image, standby_frame_bytes()) ||
        !rm::android::standby_frame_has_exact_size(
            options.legacy_standby_image, standby_frame_bytes()))
        return;

    std::string error;
    if (!rm::android::copy_standby_frame_atomic(
            options.legacy_standby_image, options.standby_image,
            standby_frame_bytes(), 0600, error)) {
        std::cerr << "standby: cannot migrate legacy image: " << error << '\n';
        return;
    }
    std::string removal_error;
    if (!rm::android::remove_standby_frame(options.legacy_standby_image,
                                           removal_error))
        std::cerr << "standby: migrated image but could not remove volatile copy: "
                  << removal_error << '\n';
    std::cerr << "standby: migrated selected image to persistent storage\n";
}

// Dynamic-mode tuning on the wire uses app-friendly units (ms, percent) and
// 0/1 integer flags so the E-Ink Center can parse and emit them without a JSON
// bool/double reader on either side.
std::string tuning_to_json(const rm::android::DisplayTuning& t) {
    const auto area_percent = static_cast<long>(t.animation_area_fraction * 100.0 + 0.5);
    return std::string("{\"schema\":5,\"source\":\"/run/remarkable-android/display-tuning\"") +
           ",\"keepWifiAwakeDuringSleep\":" +
               (t.keep_wifi_awake_during_sleep ? "1" : "0") +
           ",\"fingerFeedbackEnabled\":" + (t.finger_feedback_enabled ? "1" : "0") +
           ",\"gestureEnabled\":" + (t.gesture_enabled ? "1" : "0") +
           ",\"gestureHoldMs\":" + std::to_string(t.gesture_hold_ns / 1000000ULL) +
           ",\"gestureSlidePx\":" + std::to_string(t.gesture_slide_px) +
           ",\"animationDetectEnabled\":" + (t.animation_detect_enabled ? "1" : "0") +
           ",\"animationAreaPercent\":" + std::to_string(area_percent) +
           ",\"updateDelayEnabled\":" + (t.update_delay_enabled ? "1" : "0") +
           ",\"updateDelayMs\":" + std::to_string(t.update_delay_ns / 1000000ULL) +
           ",\"autoRefreshEnabled\":" + (t.auto_full_refresh_enabled ? "1" : "0") +
           ",\"autoRefreshSeconds\":" +
               std::to_string(t.auto_full_refresh_interval_ns / 1000000000ULL) +
           ",\"refreshAfterTaps\":" + std::to_string(t.refresh_after_taps) +
           ",\"ghostDebtPercent\":" + std::to_string(t.ghost_debt_percent) +
           ",\"ghostDebtPresents\":" + std::to_string(t.ghost_debt_present_count) +
           ",\"settleMs\":" + std::to_string(t.settle_interval_ns / 1000000ULL) +
           ",\"fullRefreshIdleMs\":" + std::to_string(t.full_refresh_idle_ns / 1000000ULL) +
           ",\"animationWindowMs\":" +
               std::to_string(t.animation_detection_window_ns / 1000000ULL) +
           ",\"animationQuietMs\":" +
               std::to_string(t.animation_quiet_interval_ns / 1000000ULL) +
           ",\"smallUpdateAreaPercent\":" +
               std::to_string(t.small_update_area_percent) +
           ",\"smallUpdateWindowMs\":" +
               std::to_string(t.small_update_window_ns / 1000000ULL) +
           ",\"pinnedFullRefreshSeconds\":" +
               std::to_string(t.override_full_refresh_interval_ns / 1000000000ULL) +
           ",\"motionFlashDebtPercent\":" +
               std::to_string(t.motion_flash_debt_percent) + "}";
}

std::string color_adjustment_to_json(const rm::android::ColorAdjustment& value) {
    const auto v = rm::android::sanitize_color_adjustment(value);
    return "{\"brightness\":" + std::to_string(v.brightness) +
           ",\"contrast\":" + std::to_string(v.contrast) +
           ",\"gamma\":" + std::to_string(v.gamma) +
           ",\"saturation\":" + std::to_string(v.saturation) +
           ",\"hue\":" + std::to_string(v.hue) +
           ",\"temperature\":" + std::to_string(v.temperature) +
           ",\"tint\":" + std::to_string(v.tint) +
           ",\"red\":" + std::to_string(v.red) +
           ",\"green\":" + std::to_string(v.green) +
           ",\"blue\":" + std::to_string(v.blue) + "}";
}

bool signal_display_daemon(const Options& options, int signal_number) {
    const auto pid_text = read_one_line(options.display_pid);
    if (!pid_text) return false;
    try {
        const auto pid = static_cast<pid_t>(std::stol(*pid_text));
        return pid > 1 && ::kill(pid, signal_number) == 0;
    } catch (...) {
        return false;
    }
}

bool run_systemctl(const char* action) {
    for (const char* path : {"/bin/systemctl", "/usr/bin/systemctl"}) {
        if (::access(path, X_OK) == 0) {
            // --no-block reports whether systemd accepted the job without making
            // the control socket wait for suspend/reboot to complete.
            return run_command({path, "--no-block", action}).status == 0;
        }
    }
    return false;
}

bool send_sleep_control(const Options& options, std::string_view message) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (options.sleep_control.size() >= sizeof(address.sun_path)) return false;
    std::memcpy(address.sun_path, options.sleep_control.c_str(),
                options.sleep_control.size() + 1);
    const int socket = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (socket < 0) return false;
    const auto count = ::sendto(socket, message.data(), message.size(), MSG_NOSIGNAL,
                                reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    const int saved = errno;
    ::close(socket);
    errno = saved;
    return count == static_cast<ssize_t>(message.size());
}

std::uint64_t next_settled_refresh_request_id() {
    static std::uint64_t next = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    ++next;
    if (next == 0) ++next;
    return next;
}

bool send_settled_refresh(const Options& options,
                          rm::android::SettledRefreshKind kind,
                          const rm::android::Rect& region) {
    const rm::android::SettledRefreshRequest request{
        next_settled_refresh_request_id(), kind, region};
    const auto text = rm::android::serialize_settled_refresh_request(request);
    return !text.empty() &&
           write_text_file_atomic(options.settled_refresh_request, text) &&
           signal_display_daemon(options, SIGHUP);
}

std::string handle(const rm::android::JsonRpcRequest& request, const Options& options,
                   rm::android::CpuBoostController& cpu_boost) {
    using namespace rm::android;
    if (request.method == "battery.get") {
        const auto capacity = read_one_line(options.power_supply + "/capacity");
        const auto status = read_one_line(options.power_supply + "/status");
        if (!capacity || !status) return json_rpc_error(request, -32010, "battery provider unavailable");
        return json_rpc_result(request, "{\"capacity\":" + *capacity + ",\"status\":\"" +
                                           json_escape(*status) + "\"}");
    }
    if (request.method == "system.homeSettled") {
        if (!write_text_file_atomic(options.home_settled_file, "ready\n"))
            return json_rpc_error(request, -32012,
                                  "cannot record the Home readiness endpoint");
        return json_rpc_result(request, "{\"accepted\":true}");
    }
    if (request.method == "eink.fullRefresh" || request.method == "display.fullRefresh") {
        const auto settled = json_integer_field(request.raw, "settled").value_or(0);
        if (settled != 0 && settled != 1)
            return json_rpc_error(request, -32602, "settled must be 0 or 1");
        const auto x = json_integer_field(request.raw, "x");
        const auto y = json_integer_field(request.raw, "y");
        const auto width = json_integer_field(request.raw, "width");
        const auto height = json_integer_field(request.raw, "height");
        const bool any_region = x || y || width || height;
        const bool complete_region = x && y && width && height;
        if ((any_region && !complete_region) || (any_region && settled == 0)) {
            return json_rpc_error(
                request, -32602,
                "x, y, width, and height require a settled full refresh");
        }
        // Manual navbar refreshes remain immediate (SIGUSR1). Binary shade
        // endpoints use SIGHUP so displayd waits for the real guest frame
        // stream to become quiet before refreshing its canonical final frame.
        rm::android::Rect region{
            0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
            static_cast<std::int32_t>(rm::android::kDisplayHeight)};
        auto kind = rm::android::SettledRefreshKind::full_panel;
        if (complete_region) {
            if (*x < 0 || *y < 0 || *width <= 0 || *height <= 0 ||
                *x > INT32_MAX || *y > INT32_MAX ||
                *width > INT32_MAX || *height > INT32_MAX) {
                return json_rpc_error(request, -32602,
                                      "settled activity region is outside the display");
            }
            region = {static_cast<std::int32_t>(*x), static_cast<std::int32_t>(*y),
                      static_cast<std::int32_t>(*width),
                      static_cast<std::int32_t>(*height)};
            const rm::android::SettledRefreshRequest candidate{
                1, rm::android::SettledRefreshKind::full_panel_region_endpoint,
                region};
            if (!rm::android::valid_settled_refresh_request(candidate)) {
                return json_rpc_error(request, -32602,
                                      "settled activity region is outside the display");
            }
            kind = rm::android::SettledRefreshKind::full_panel_region_endpoint;
        }
        const bool sent = settled == 1
            ? send_settled_refresh(options, kind, region)
            : signal_display_daemon(options, SIGUSR1);
        if (!sent)
            return json_rpc_error(request, -32011, "display refresh request failed");
        return json_rpc_result(request, "{\"accepted\":true}");
    }
    if (request.method == "eink.refreshRegion") {
        const auto x = json_integer_field(request.raw, "x");
        const auto y = json_integer_field(request.raw, "y");
        const auto width = json_integer_field(request.raw, "width");
        const auto height = json_integer_field(request.raw, "height");
        if (!x || !y || !width || !height || *x < 0 || *y < 0 ||
            *width <= 0 || *height <= 0 ||
            *x > INT32_MAX || *y > INT32_MAX ||
            *width > INT32_MAX || *height > INT32_MAX) {
            return json_rpc_error(request, -32602,
                                  "x, y, width, and height must describe a visible region");
        }
        const rm::android::Rect region{
            static_cast<std::int32_t>(*x), static_cast<std::int32_t>(*y),
            static_cast<std::int32_t>(*width), static_cast<std::int32_t>(*height)};
        const rm::android::SettledRefreshRequest candidate{
            1, rm::android::SettledRefreshKind::mono_quality_region, region};
        if (!rm::android::valid_settled_refresh_request(candidate))
            return json_rpc_error(request, -32602, "refresh region is outside the display");
        if (!send_settled_refresh(
                options, rm::android::SettledRefreshKind::mono_quality_region, region)) {
            return json_rpc_error(request, -32011, "display refresh request failed");
        }
        return json_rpc_result(request,
            "{\"accepted\":true,\"waveform\":\"mono-quality\"}");
    }
    if (request.method == "eink.getPolicy") {
        auto override_text = read_one_line(options.display_mode_file).value_or("auto");
        PolicyOverride parsed{};
        if (!rm::android::parse_policy_override(override_text, parsed)) override_text = "auto";
        return json_rpc_result(request,
            "{\"tileSize\":32,\"interactive\":\"mono-fast\",\"text\":\"mono-quality\","
            "\"color\":\"color\",\"override\":\"" + json_escape(override_text) + "\"}");
    }
    if (request.method == "eink.setPolicy") {
        const auto mode = json_string_field(request.raw, "mode");
        PolicyOverride parsed{};
        if (!mode || !rm::android::parse_policy_override(*mode, parsed))
            return json_rpc_error(
                request, -32602,
                "mode must be auto, mono_fast, mono_quality, color, "
                "or color_full_gpu_ghost");
        const auto cold_start = json_integer_field(request.raw, "cold_start").value_or(0);
        if (cold_start != 0 && cold_start != 1)
            return json_rpc_error(request, -32602, "cold_start must be 0 or 1");
        // Older guests only call setPolicy for a foreground edge, so absence
        // remains true. The current picker explicitly sends false: changing a
        // waveform while its task-less overlay is visible must not make that
        // transitional surface look like a newly launched application.
        const auto activity_edge =
            json_integer_field(request.raw, "activity_edge").value_or(1);
        if (activity_edge != 0 && activity_edge != 1)
            return json_rpc_error(request, -32602, "activity_edge must be 0 or 1");
        const auto component_edge =
            json_integer_field(request.raw, "component_edge").value_or(0);
        if (component_edge != 0 && component_edge != 1)
            return json_rpc_error(request, -32602, "component_edge must be 0 or 1");
        const auto transition_edge =
            json_integer_field(request.raw, "transition_edge").value_or(0);
        if (transition_edge != 0 && transition_edge != 1)
            return json_rpc_error(request, -32602, "transition_edge must be 0 or 1");
        if (activity_edge + component_edge + transition_edge > 1)
            return json_rpc_error(request, -32602,
                                  "activity, component, and transition edges are mutually exclusive");
        std::uint32_t reader_pages = 0;
        const auto requested_reader_pages =
            json_integer_field(request.raw, "reader_pages");
        if (requested_reader_pages) {
            if (*requested_reader_pages < 0 || *requested_reader_pages > 20)
                return json_rpc_error(request, -32602,
                                      "reader_pages must be between 0 and 20");
            reader_pages = static_cast<std::uint32_t>(*requested_reader_pages);
        } else {
            // A task-transition notification and the task-less mode picker do
            // not own profile cadence. Preserve the current anonymous value so
            // these partial writes cannot briefly disable reader accounting.
            rm::android::ForegroundPolicySignal previous;
            if (rm::android::parse_foreground_policy_signal(
                    read_text_file(options.display_mode_file), previous) &&
                previous.has_reader_pages) {
                reader_pages = previous.reader_pages;
            }
        }
        const auto canonical = std::string(rm::android::policy_override_name(parsed));
        // DisplayModeService already calls this RPC on every foreground-package
        // edge, even if both apps selected the same mode. Preserve that useful
        // activity signal instead of reducing the file to mode text and making
        // displayd guess from elapsed time. A monotonic generation conveys no
        // package identity and remains backward-compatible with first-line
        // readers such as eink.getPolicy.
        static std::uint64_t last_activity_generation = 0;
        static std::uint64_t last_component_generation = 0;
        static std::uint64_t last_transition_generation = 0;
        std::uint64_t activity_generation = 0;
        if (activity_edge == 1) {
            activity_generation = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            if (activity_generation <= last_activity_generation &&
                last_activity_generation != std::numeric_limits<std::uint64_t>::max())
                activity_generation = last_activity_generation + 1U;
            last_activity_generation = activity_generation;
        }
        std::uint64_t component_generation = 0;
        if (component_edge == 1) {
            component_generation = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            if (component_generation <= last_component_generation &&
                last_component_generation != std::numeric_limits<std::uint64_t>::max())
                component_generation = last_component_generation + 1U;
            last_component_generation = component_generation;
        }
        // Keep the newest pre-transition edge on the following authoritative
        // policy write. Two rapid SIGUSR2 notifications can coalesce; the
        // persisted generation still lets displayd revoke the stale endpoint
        // before it handles that launch/component edge.
        std::uint64_t transition_generation = last_transition_generation;
        if (transition_edge == 1) {
            transition_generation = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            if (transition_generation <= last_transition_generation &&
                last_transition_generation != std::numeric_limits<std::uint64_t>::max())
                transition_generation = last_transition_generation + 1U;
            last_transition_generation = transition_generation;
        }
        if (!write_text_file_atomic(
                options.display_mode_file,
                rm::android::serialize_foreground_policy_signal(
                    parsed, activity_generation, cold_start == 1,
                    component_generation, transition_generation,
                    reader_pages)))
            return json_rpc_error(request, -32012, "cannot record display mode");
        if (!signal_display_daemon(options, SIGUSR2))
            return json_rpc_error(request, -32011, "display daemon unavailable");
        return json_rpc_result(request, "{\"mode\":\"" + canonical + "\"}");
    }
    if (request.method == "eink.getColorAdjustment") {
        return json_rpc_result(request, color_adjustment_to_json(
            parse_color_adjustment(read_text_file(options.display_color_file))));
    }
    if (request.method == "eink.setColorAdjustment") {
        const auto value = apply_color_adjustment_json(
            parse_color_adjustment(read_text_file(options.display_color_file)),
            request.raw);
        if (!write_text_file(options.display_color_file,
                             serialize_color_adjustment(value)))
            return json_rpc_error(request, -32012,
                                  "cannot record color adjustment");
        if (!signal_display_daemon(options, SIGUSR2))
            return json_rpc_error(request, -32011, "display daemon unavailable");
        return json_rpc_result(request, color_adjustment_to_json(value));
    }
    if (request.method == "eink.getTuning" || request.method == "display.getTuning") {
        const auto current =
            rm::android::parse_display_tuning(read_text_file(options.display_tuning_file));
        return json_rpc_result(request, tuning_to_json(current));
    }
    if (request.method == "display.getMetrics") {
        // The metrics schema is displayd-owned JSON. Relay it verbatim so the
        // app cannot lose new counters merely because androidd was not rebuilt
        // at the same time. The cap is far above the current ~10 KiB payload
        // while making a corrupted file harmless to this control process.
        const auto metrics =
            read_bounded_json_object(options.display_metrics_file, 128U * 1024U);
        if (!metrics)
            return json_rpc_error(request, -32040,
                                  "display metrics unavailable");
        return json_rpc_result(request, *metrics);
    }
    if (request.method == "eink.setTuning" || request.method == "display.setTuning") {
        // Start from the persisted config so the app can send only the fields
        // it changed; every field is clamped to a safe range.
        auto tuning =
            rm::android::parse_display_tuning(read_text_file(options.display_tuning_file));
        if (const auto v = json_integer_field(request.raw, "keepWifiAwakeDuringSleep"))
            tuning.keep_wifi_awake_during_sleep = *v != 0;
        if (const auto v = json_integer_field(request.raw, "fingerFeedbackEnabled"))
            tuning.finger_feedback_enabled = *v != 0;
        if (const auto v = json_integer_field(request.raw, "gestureEnabled"))
            tuning.gesture_enabled = *v != 0;
        if (const auto v = json_integer_field(request.raw, "gestureHoldMs"))
            tuning.gesture_hold_ns =
                static_cast<std::uint64_t>(std::clamp<std::int64_t>(*v, 0, 5000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "gestureSlidePx"))
            tuning.gesture_slide_px = static_cast<std::int32_t>(std::clamp<std::int64_t>(*v, 1, 4000));
        if (const auto v = json_integer_field(request.raw, "animationDetectEnabled"))
            tuning.animation_detect_enabled = *v != 0;
        if (const auto v = json_integer_field(request.raw, "animationAreaPercent"))
            tuning.animation_area_fraction =
                static_cast<double>(std::clamp<std::int64_t>(*v, 1, 100)) / 100.0;
        if (const auto v = json_integer_field(request.raw, "updateDelayEnabled"))
            tuning.update_delay_enabled = *v != 0;
        if (const auto v = json_integer_field(request.raw, "updateDelayMs"))
            tuning.update_delay_ns =
                static_cast<std::uint64_t>(std::clamp<std::int64_t>(*v, 0, 5000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "autoRefreshEnabled"))
            tuning.auto_full_refresh_enabled = *v != 0;
        if (const auto v = json_integer_field(request.raw, "autoRefreshSeconds"))
            tuning.auto_full_refresh_interval_ns =
                static_cast<std::uint64_t>(std::clamp<std::int64_t>(*v, 1, 3600)) * 1000000000ULL;
        if (const auto v = json_integer_field(request.raw, "refreshAfterTaps"))
            tuning.refresh_after_taps = static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(*v, 0, 1000));
        if (const auto v = json_integer_field(request.raw, "ghostDebtPercent"))
            tuning.ghost_debt_percent = static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(*v, 1, 100000));
        if (const auto v = json_integer_field(request.raw, "ghostDebtPresents"))
            tuning.ghost_debt_present_count = static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(*v, 1, 100000));
        if (const auto v = json_integer_field(request.raw, "settleMs"))
            tuning.settle_interval_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 0, 5000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "fullRefreshIdleMs"))
            tuning.full_refresh_idle_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 0, 60000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "animationWindowMs"))
            tuning.animation_detection_window_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 0, 5000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "animationQuietMs"))
            tuning.animation_quiet_interval_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 0, 5000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "smallUpdateAreaPercent"))
            tuning.small_update_area_percent = static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(*v, 1, 100));
        if (const auto v = json_integer_field(request.raw, "smallUpdateWindowMs"))
            tuning.small_update_window_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 0, 10000)) * 1000000ULL;
        if (const auto v = json_integer_field(request.raw, "pinnedFullRefreshSeconds"))
            tuning.override_full_refresh_interval_ns = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(*v, 1, 3600)) * 1000000000ULL;
        if (const auto v = json_integer_field(request.raw, "motionFlashDebtPercent"))
            tuning.motion_flash_debt_percent = static_cast<std::uint32_t>(
                std::clamp<std::int64_t>(*v, 0, 100000));
        if (!write_text_file(options.display_tuning_file,
                             rm::android::serialize_display_tuning(tuning)))
            return json_rpc_error(request, -32012, "cannot record display tuning");
        if (!signal_display_daemon(options, SIGUSR2))
            return json_rpc_error(request, -32011, "display daemon unavailable");
        return json_rpc_result(request, tuning_to_json(tuning));
    }
    // Standby artwork. show/clear are edge-triggered requests the display
    // daemon polls; setImage promotes the frame the guest dropped at the fixed
    // upload path into the daemon-owned store after checking its exact size.
    if (request.method == "standby.show" || request.method == "standby.clear") {
        const std::string state = request.method == "standby.show" ? "show" : "clear";
        if (!write_text_file(options.standby_request, state + "\n"))
            return json_rpc_error(request, -32050, "cannot record the standby request");
        return json_rpc_result(request, "{\"standby\":\"" + state + "\"}");
    }
    if (request.method == "standby.setImage") {
        std::string error;
        if (!rm::android::copy_standby_frame_atomic(
                options.standby_upload, options.standby_image,
                standby_frame_bytes(), 0600, error))
            return json_rpc_error(request, -32052, error);
        std::string removal_error;
        if (!rm::android::remove_standby_frame(options.standby_upload,
                                               removal_error))
            std::cerr << "standby: stored image but could not remove upload: "
                      << removal_error << '\n';
        return json_rpc_result(request, "{\"stored\":true}");
    }
    if (request.method == "standby.status") {
        const bool configured = rm::android::standby_frame_has_exact_size(
            options.standby_image, standby_frame_bytes());
        return json_rpc_result(request, std::string("{\"configured\":") +
                                            (configured ? "true}" : "false}"));
    }
    if (request.method == "standby.getImage") {
        if (!rm::android::standby_frame_has_exact_size(
                options.standby_image, standby_frame_bytes()))
            return json_rpc_error(request, -32053, "no custom standby image is selected");
        std::string error;
        if (!rm::android::copy_standby_frame_atomic(
                options.standby_image, options.standby_preview_upload,
                standby_frame_bytes(), 0644, error))
            return json_rpc_error(request, -32054, error);
        return json_rpc_result(request, "{\"exported\":true}");
    }
    if (request.method == "standby.clearImage") {
        for (const auto* path : {&options.standby_image,
                                 &options.legacy_standby_image,
                                 &options.standby_preview_upload,
                                 &options.standby_upload}) {
            std::string error;
            if (!rm::android::remove_standby_frame(*path, error))
                return json_rpc_error(request, -32055, error);
        }
        return json_rpc_result(request, "{\"configured\":false}");
    }
    if (request.method == "sleep.setScreen") {
        const auto off = json_integer_field(request.raw, "off");
        if (!off || (*off != 0 && *off != 1))
            return json_rpc_error(request, -32602, "off (0 or 1) is required");
        const bool screen_off = *off != 0;
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            if (!set_standby_base_freeze(options, screen_off)) {
                if (screen_off)
                    std::cerr << "androidd: screen-off lease could not freeze the Move standby base\n";
                else
                    std::cerr << "androidd: screen-on lease could not release the Move standby base\n";
            }
        }
        if (!send_sleep_control(options, rm::android::sleep::screen_message(screen_off)))
            return json_rpc_error(request, -32054, "sleep coordinator unavailable");
        return json_rpc_result(request, std::string("{\"screenOff\":") +
                                            (screen_off ? "true" : "false") + "}");
    }
    // Firmware palm rejection. Rejecting palms also rejects light fingertips,
    // so this is off by default and turned back on for apps used with the pen.
    if (request.method == "touch.getPalmRejection") {
        const auto value = read_integer_file(options.touch_palm_reject);
        if (!value) return json_rpc_error(request, -32053, "palm rejection unavailable");
        return json_rpc_result(request, std::string("{\"enabled\":") +
                                            (*value != 0 ? "1" : "0") + "}");
    }
    if (request.method == "touch.setPalmRejection") {
        const auto enabled = json_integer_field(request.raw, "enabled");
        if (!enabled) return json_rpc_error(request, -32602, "enabled (0 or 1) is required");
        if (!write_text_file(options.touch_palm_reject, *enabled != 0 ? "1\n" : "0\n"))
            return json_rpc_error(request, -32053, "palm rejection unavailable");
        return json_rpc_result(request, std::string("{\"enabled\":") +
                                            (*enabled != 0 ? "1" : "0") + "}");
    }
    if (request.method == "brightness.get") {
        const auto value = read_integer_file(options.backlight + "/brightness");
        const auto maximum = read_integer_file(options.backlight + "/max_brightness");
        if (!value || !maximum)
            return json_rpc_error(request, -32040, "frontlight unavailable");
        return json_rpc_result(request, "{\"value\":" + std::to_string(*value) +
                                            ",\"max\":" + std::to_string(*maximum) + "}");
    }
    if (request.method == "brightness.set") {
        const auto requested = json_integer_field(request.raw, "value");
        const auto maximum = read_integer_file(options.backlight + "/max_brightness");
        if (!maximum || *maximum <= 0)
            return json_rpc_error(request, -32040, "frontlight unavailable");
        if (!requested)
            return json_rpc_error(request, -32602, "integer value is required");
        const auto clamped = std::max<std::int64_t>(0, std::min(*requested, *maximum));
        // A stock session's sleep powers the LED controller down via
        // bl_power, which the brightness value does not touch; re-enable it
        // so a slider move always produces light. Best effort: absent on the
        // simulator, and 0 is the driver's normal on state.
        (void)write_text_file(options.backlight + "/bl_power", "0");
        if (!write_text_file(options.backlight + "/brightness", std::to_string(clamped)))
            return json_rpc_error(request, -32041, "frontlight write failed");
        const auto applied = read_integer_file(options.backlight + "/brightness");
        return json_rpc_result(request, "{\"value\":" + std::to_string(applied.value_or(clamped)) +
                                            ",\"max\":" + std::to_string(*maximum) + "}");
    }
    if (request.method == "wifi.scan") return wifi_scan(request, options);
    if (request.method == "wifi.status") return wifi_status(request, options);
    if (request.method == "wifi.connect") return wifi_connect(request, options);
    if (request.method == "wifi.forget") return wifi_forget(request, options);
    if (request.method == "wifi.setEnabled") return wifi_set_enabled(request, options);
    if (request.method == "power.setMode") {
        const auto mode = json_string_field(request.raw, "mode");
        const auto enabled = json_integer_field(request.raw, "enabled");
        if (!mode || !enabled)
            return json_rpc_error(request, -32602, "mode and enabled are required");
        bool screen_forwarded = true;
        if (*mode == "low_power") {
            cpu_boost.set_low_power(*enabled != 0);
        } else if (*mode == "interactive") {
            // This host RPC is synchronous inside the native Power HAL. On
            // Move, publish the latch before returning so every later HWC
            // frame observes a frozen pre-blank panel base. Ferrari compiles
            // this branch out and retains its established standby behavior.
            if constexpr (rm::android::kRequiresFrozenStandbyBase) {
                if (!set_standby_base_freeze(options, *enabled == 0)) {
                    if (*enabled == 0)
                        std::cerr << "androidd: interactive edge could not freeze the Move standby base\n";
                    else
                        std::cerr << "androidd: interactive edge could not release the Move standby base\n";
                }
            }
            cpu_boost.set_interactive(*enabled != 0);
            // PowerManager reaches the native Power HAL before Android can
            // freeze ordinary application processes for screen-off. Forward
            // that authoritative edge directly; E-Ink Center still renews it
            // as a lease, but standby input suppression no longer depends on
            // a Java BroadcastReceiver winning the freezer race.
            screen_forwarded = send_sleep_control(
                options, rm::android::sleep::screen_message(*enabled == 0));
            if (!screen_forwarded)
                std::cerr << "androidd: interactive power edge could not reach sleepd\n";
        } else if ((*mode == "launch" || *mode == "expensive_rendering") && *enabled != 0) {
            std::string ignored;
            static_cast<void>(cpu_boost.boost(*mode == "launch" ? 900U : 500U, ignored));
        } else if (*mode != "launch" && *mode != "expensive_rendering") {
            return json_rpc_error(request, -32602, "unsupported power mode");
        }
        const auto status = cpu_boost.status();
        return json_rpc_result(request,
            std::string("{\"accepted\":true,\"active\":") +
            (status.active ? "true" : "false") +
            ",\"screenForwarded\":" + (screen_forwarded ? "true" : "false") + "}");
    }
    if (request.method == "power.boost") {
        const auto duration = json_integer_field(request.raw, "durationMs").value_or(250);
        const auto clamped = static_cast<std::uint32_t>(
            std::clamp<std::int64_t>(duration <= 0 ? 250 : duration, 1, 1500));
        std::string reason;
        const bool applied = cpu_boost.boost(clamped, reason);
        return json_rpc_result(request,
            std::string("{\"applied\":") + (applied ? "true" : "false") +
            ",\"reason\":\"" + json_escape(reason) + "\"}");
    }
    if (request.method == "power.getPerformanceStatus") {
        const auto status = cpu_boost.status();
        return json_rpc_result(request,
            std::string("{\"available\":") + (status.available ? "true" : "false") +
            ",\"active\":" + (status.active ? "true" : "false") +
            ",\"lowPower\":" + (status.low_power ? "true" : "false") +
            ",\"interactive\":" + (status.interactive ? "true" : "false") +
            ",\"applied\":" + std::to_string(status.applied) +
            ",\"suppressed\":" + std::to_string(status.suppressed) +
            ",\"restored\":" + std::to_string(status.restored) +
            ",\"targetFrequency\":" + std::to_string(status.target_frequency) + "}");
    }
    if (request.method == "power.suspend") {
        if (!options.allow_power) return json_rpc_error(request, -32030, "power actions are disabled");
        if (::access("/run/remarkable-android/inhibit-suspend", F_OK) == 0)
            return json_rpc_error(request, -32032, "suspend is inhibited");
        // Never force systemd-suspend past Android's blockers. Ask Android to
        // turn its screen off; SystemSuspend then publishes the aggregate
        // blocker transition and the host coordinator owns autosleep.
        const auto result = run_command({options.runc, "exec", options.container,
                                         "/system/bin/input", "keyevent", "223"}, {},
                                        std::chrono::seconds(3));
        if (result.status != 0)
            return json_rpc_error(request, -32031, "cannot request Android sleep");
        return json_rpc_result(request, "{\"scheduled\":true}");
    }
    // power.rebootStock is the original, misleading name of power.reboot. It
    // never selected the stock slot: the boot selector decides what comes up,
    // and the release policy keeps Android selected. Older guests still send it.
    if (request.method == "power.reboot" || request.method == "power.rebootStock" ||
        request.method == "power.off") {
        if (!options.allow_power) return json_rpc_error(request, -32030, "power actions are disabled");
        const char* action = request.method == "power.off" ? "poweroff" : "reboot";
        if (!run_systemctl(action)) return json_rpc_error(request, -32031, "cannot schedule power action");
        return json_rpc_result(request, "{\"scheduled\":true}");
    }
    if (request.method == "session.switchToStock") {
        // Same trust class as the power actions: the caller is asking for the
        // container this daemon serves to be torn down or frozen.
        if (!options.allow_power) return json_rpc_error(request, -32030, "power actions are disabled");
        if (!write_text_file_atomic(options.session_request, "stock\n"))
            return json_rpc_error(request, -32033, "cannot reach the session broker");
        // The broker consumes the file within a second; the reply must go out
        // before the switch stops this daemon's clients.
        return json_rpc_result(request, "{\"accepted\":true}");
    }
    if (request.method == "session.getXovi") {
        const bool enabled = rm::android::xovi::preference_enabled(
            read_one_line(options.xovi_preference).value_or("disabled"));
        std::error_code failure;
        bool library_available =
            std::filesystem::is_regular_file(options.xovi_library, failure) &&
            !failure && ::access(options.xovi_library.c_str(), R_OK) == 0;
        if (library_available) {
            const auto size = std::filesystem::file_size(options.xovi_library, failure);
            library_available = !failure && size > 0;
        }
        failure.clear();
        const bool service_root_available =
            std::filesystem::is_directory(options.xovi_service_root, failure) &&
            std::filesystem::is_directory(
                std::filesystem::path(options.xovi_service_root) / "extensions.d",
                failure) &&
            std::filesystem::is_directory(
                std::filesystem::path(options.xovi_service_root) / "exthome",
                failure);
        const XoviStatus status = read_xovi_status(options.xovi_status);
        return json_rpc_result(request,
            std::string("{\"enabled\":") + (enabled ? "true" : "false") +
            ",\"available\":" +
            (library_available && service_root_available ? "true" : "false") +
            ",\"lastResult\":\"" + json_escape(status.result) +
            "\",\"detail\":\"" + json_escape(status.detail) + "\"}");
    }
    if (request.method == "session.setXovi") {
        const auto enabled = json_integer_field(request.raw, "enabled");
        if (!enabled || (*enabled != 0 && *enabled != 1))
            return json_rpc_error(request, -32602, "enabled (0 or 1) is required");
        if (!write_text_file_atomic(options.xovi_preference,
                                    *enabled != 0 ? "enabled\n" : "disabled\n"))
            return json_rpc_error(request, -32035, "cannot store the XOVI session preference");
        return json_rpc_result(request,
            std::string("{\"enabled\":") + (*enabled != 0 ? "true" : "false") + "}");
    }
    if (request.method == "session.status") {
        // A missing state file means the broker has never run: plain Android.
        const auto state = read_one_line(options.session_state);
        return json_rpc_result(request,
            "{\"state\":\"" + json_escape(state.value_or("android")) + "\"}");
    }
    return json_rpc_error(request, -32601, "method not found");
}

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--allow-power") options.allow_power = true;
        else if (argument == "--socket" || argument == "--power-supply" || argument == "--display-pid" ||
                 argument == "--wpa-cli" || argument == "--wifi-interface" ||
                 argument == "--backlight" || argument == "--display-mode-file" ||
                 argument == "--display-color-file" ||
                 argument == "--display-tuning-file" ||
                 argument == "--display-metrics-file" ||
                 argument == "--settled-refresh-request" ||
                 argument == "--home-settled-file" ||
                 argument == "--standby-request" ||
                 argument == "--standby-freeze" ||
                 argument == "--sleep-control" || argument == "--runc" ||
                 argument == "--container" ||
                 argument == "--standby-image" ||
                 argument == "--legacy-standby-image" ||
                 argument == "--standby-upload" ||
                 argument == "--standby-preview-upload" ||
                 argument == "--palm-reject-path" || argument == "--cpufreq-root" ||
                 argument == "--thermal-root" || argument == "--session-request" ||
                 argument == "--session-state" ||
                 argument == "--xovi-preference" || argument == "--xovi-library" ||
                 argument == "--xovi-service-root" || argument == "--xovi-status") {
            if (++i >= argc) return false;
            if (argument == "--socket") options.socket = argv[i];
            else if (argument == "--power-supply") options.power_supply = argv[i];
            else if (argument == "--display-pid") options.display_pid = argv[i];
            else if (argument == "--wpa-cli") options.wpa_cli = argv[i];
            else if (argument == "--backlight") options.backlight = argv[i];
            else if (argument == "--display-mode-file") options.display_mode_file = argv[i];
            else if (argument == "--display-color-file") options.display_color_file = argv[i];
            else if (argument == "--display-tuning-file") options.display_tuning_file = argv[i];
            else if (argument == "--display-metrics-file") options.display_metrics_file = argv[i];
            else if (argument == "--settled-refresh-request")
                options.settled_refresh_request = argv[i];
            else if (argument == "--home-settled-file")
                options.home_settled_file = argv[i];
            else if (argument == "--standby-request") options.standby_request = argv[i];
            else if (argument == "--standby-freeze") options.standby_freeze = argv[i];
            else if (argument == "--sleep-control") options.sleep_control = argv[i];
            else if (argument == "--runc") options.runc = argv[i];
            else if (argument == "--container") options.container = argv[i];
            else if (argument == "--standby-image") options.standby_image = argv[i];
            else if (argument == "--legacy-standby-image")
                options.legacy_standby_image = argv[i];
            else if (argument == "--standby-upload") options.standby_upload = argv[i];
            else if (argument == "--standby-preview-upload")
                options.standby_preview_upload = argv[i];
            else if (argument == "--palm-reject-path") options.touch_palm_reject = argv[i];
            else if (argument == "--cpufreq-root") options.cpufreq_root = argv[i];
            else if (argument == "--thermal-root") options.thermal_root = argv[i];
            else if (argument == "--session-request") options.session_request = argv[i];
            else if (argument == "--session-state") options.session_state = argv[i];
            else if (argument == "--xovi-preference") options.xovi_preference = argv[i];
            else if (argument == "--xovi-library") options.xovi_library = argv[i];
            else if (argument == "--xovi-service-root") options.xovi_service_root = argv[i];
            else if (argument == "--xovi-status") options.xovi_status = argv[i];
            else options.wifi_interface = argv[i];
        } else return false;
    }
    return true;
}
}

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-androidd [--socket PATH] [--power-supply PATH]"
                     " [--display-pid PATH]"
                     " [--display-metrics-file PATH]"
                     " [--settled-refresh-request PATH]"
                     " [--home-settled-file PATH]"
                     " [--standby-freeze PATH]"
                     " [--standby-image PATH] [--legacy-standby-image PATH]"
                     " [--standby-upload PATH] [--standby-preview-upload PATH]"
                     " [--xovi-preference PATH] [--xovi-library PATH]"
                     " [--xovi-service-root PATH] [--xovi-status PATH]"
                     " [--allow-power]\n";
        return 2;
    }
    options.power_supply = resolve_battery_supply(options.power_supply);
    options.touch_palm_reject = resolve_palm_reject(options.touch_palm_reject);
    std::cerr << "androidd: battery=" << options.power_supply
              << " palm-reject=" << options.touch_palm_reject << '\n';
    migrate_legacy_standby_image(options);
    struct sigaction stop_action {};
    stop_action.sa_handler = request_stop;
    sigemptyset(&stop_action.sa_mask);
    // Deliberately omit SA_RESTART so SIGTERM interrupts accept4 and systemd
    // gets a prompt, clean shutdown (including cpufreq restoration).
    if (::sigaction(SIGINT, &stop_action, nullptr) < 0 ||
        ::sigaction(SIGTERM, &stop_action, nullptr) < 0) {
        std::cerr << "cannot install signal handlers: " << std::strerror(errno) << '\n';
        return 1;
    }
    rm::android::CpuBoostController cpu_boost(
        {options.cpufreq_root, options.thermal_root, 70'000, 1'500});
    std::string boost_error;
    if (!cpu_boost.initialize(boost_error))
        std::cerr << "power hints unavailable: " << boost_error << '\n';

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (options.socket.size() >= sizeof(address.sun_path)) { std::cerr << "socket path too long\n"; return 2; }
    std::memcpy(address.sun_path, options.socket.c_str(), options.socket.size() + 1);
    const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0) { std::cerr << std::strerror(errno) << '\n'; return 1; }
    ::unlink(options.socket.c_str());
    if (::bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
        ::chmod(options.socket.c_str(), 0660) < 0 ||
        ::chown(options.socket.c_str(), 0, rm::android::kHostControlGroup) < 0 ||
        ::listen(server, 8) < 0) {
        std::cerr << "control socket: " << std::strerror(errno) << '\n';
        ::close(server); return 1;
    }
    while (!stop_requested) {
        const int client = ::accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR && !stop_requested) continue;
            break;
        }
        PeerAuthorization authorization;
        if (!authenticate_control_peer(client, authorization)) {
            std::cerr << "androidd: rejected unauthenticated control peer\n";
            ::close(client);
            continue;
        }
        if (!bound_control_io(client)) {
            std::cerr << "androidd: cannot bound control peer I/O: "
                      << std::strerror(errno) << '\n';
            ::close(client);
            continue;
        }
        std::array<char, 16385> buffer{};
        const auto count = ::read(client, buffer.data(), buffer.size() - 1);
        rm::android::JsonRpcRequest invalid;
        std::string response;
        if (count <= 0) response = rm::android::json_rpc_error(invalid, -32700, "empty request");
        else {
            std::string raw(buffer.data(), static_cast<std::size_t>(count));
            while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r')) raw.pop_back();
            std::string error;
            auto request = rm::android::parse_json_rpc_request(raw, error);
            if (!request) {
                response = rm::android::json_rpc_error(invalid, -32700, error);
            } else if (!rm::android::authorize_host_control_method(
                           authorization.identity, request->method)) {
                // Method text is peer-controlled and may contain private data
                // or log-forging control characters. Do not copy it to journald.
                std::cerr << "androidd: denied control method for uid "
                          << authorization.identity.uid << '\n';
                response = rm::android::json_rpc_error(*request, -32001,
                                                       "not authorized");
            } else {
                response = handle(*request, options, cpu_boost);
            }
        }
        const auto written = ::write(client, response.data(), response.size());
        if (written < 0) std::cerr << "control response: " << std::strerror(errno) << '\n';
        ::close(client);
    }
    ::close(server);
    ::unlink(options.socket.c_str());
    return stop_requested ? 0 : 1;
}
