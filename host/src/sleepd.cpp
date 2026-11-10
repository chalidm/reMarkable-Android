// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/sleep_protocol.hpp"
#include "rm_android/hall_policy.hpp"
#include "rm_android/control_auth.hpp"
#include "rm_android/display_tuning.hpp"
#include "rm_android/frame_protocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits.h>
#include <linux/input.h>
#include <limits>
#include <mutex>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/signalfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef RM_ANDROID_CHARGER_MODE_PATH
#define RM_ANDROID_CHARGER_MODE_PATH \
    "/sys/class/power_supply/max77963-charger/charger_mode"
#endif
#ifndef RM_ANDROID_USB_ONLINE_PATH
#define RM_ANDROID_USB_ONLINE_PATH "/sys/class/power_supply/max77963-charger/online"
#endif
#ifndef RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH
#define RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH \
    "/sys/bus/i2c/devices/1-0048/vpdd_timeout_ms"
#endif
#ifndef RM_ANDROID_PANEL_WAKEUP_NAME
#define RM_ANDROID_PANEL_WAKEUP_NAME "1-0048"
#endif

namespace {
using namespace std::chrono_literals;

// Both supported tablets expose the folio and pen-holder switches through
// this shared platform wake source. The Move's stock deep-sleep allowlist
// contains only the power key, so treating that file as the complete Android
// policy strands an otherwise functional pen-removal event until another
// source wakes the CPU. Keep the port-owned addition explicit and verify it
// through sysfs before releasing the final suspend lock.
constexpr std::array<std::string_view, 1> kRequiredSleepWakeSources{
    "gpio-hall-sensors",
};

struct Options {
    std::string socket{"/run/remarkable-android-guest/sleep-control.sock"};
    gid_t socket_gid{1000};
    uid_t guest_uid{1000};
    std::string wake_lock{"/sys/power/wake_lock"};
    std::string wake_unlock{"/sys/power/wake_unlock"};
    std::string active_wake_locks{"/sys/power/wake_lock"};
    std::string wake_lock_name{"remarkable-android-sleep"};
    std::string session_state{"/run/rm-session/state"};
    std::string enable_file{
        "/home/root/.local/share/remarkable-android/deep-sleep-enabled"};
    std::string disable_file{
        "/home/root/.local/share/remarkable-android/deep-sleep-disabled"};
    std::string inhibit_file{"/run/remarkable-android/inhibit-suspend"};
    std::string standby_request{"/run/remarkable-android/standby-request"};
    std::string standby_freeze{
        "/run/remarkable-android/standby-base-frozen"};
    std::string status_file{"/run/remarkable-android/sleep-state.json"};
    std::string wake_history_file{
        "/run/remarkable-android/sleep-wake-history.json"};
    std::string resume_probe_file{
        "/run/remarkable-android-guest/sleep-resume-probe"};
    std::string wifi_owner_file{"/run/remarkable-android/wifi-owner"};
    std::string display_tuning_file{"/run/remarkable-android/display-tuning"};
    std::string eink_tuning_preferences{
        "/var/lib/remarkable-android/data/android-data/data/"
        "com.remarkable.eink.center/shared_prefs/eink_tuning.xml"};
    std::string wifi_sleep_restore_marker{
        "/home/root/.local/share/remarkable-android/wifi-sleep-restore"};
    std::string proc_root{"/proc"};
    std::string display_pid{"/run/remarkable-android/displayd.pid"};
    std::string vpdd_timeout{RM_ANDROID_PANEL_VPDD_TIMEOUT_PATH};
    std::string wakeup_root{"/sys/class/wakeup"};
    std::string panel_wakeup_name{RM_ANDROID_PANEL_WAKEUP_NAME};
    std::string suspend_event{"/sys/devices/platform/suspend-event/target_pid"};
    std::string wake_reason{"/sys/kernel/wakeup_reasons/last_resume_reason"};
    std::string wakesrc{"/usr/sbin/syspowerwakesrc"};
    std::string sleep_wakesrc{"/etc/pm/sleep.wakesrc"};
    std::string runtime_wakesrc{"/etc/pm/runtime.wakesrc"};
    std::string charger_mode{RM_ANDROID_CHARGER_MODE_PATH};
    std::string usb_online{RM_ANDROID_USB_ONLINE_PATH};
    std::string systemctl{"/bin/systemctl"};
    std::string busctl{"/usr/bin/busctl"};
    std::string network_manager_unit{"NetworkManager.service"};
    std::string network_manager_wake_lock_name{"networkmanager"};
    std::string runc{"/usr/bin/runc"};
    std::string container{"rm-android"};
    std::string hall_device{"/dev/remarkable-hall"};
    std::string marker_device{"/dev/remarkable-marker"};
    std::chrono::milliseconds heartbeat_timeout{6s};
    std::chrono::milliseconds screen_heartbeat_timeout{12s};
    std::chrono::milliseconds standby_timeout{3s};
    std::chrono::milliseconds panel_timeout{15s};
    std::chrono::milliseconds resume_grace{2s};
    std::chrono::milliseconds power_wake_grace{2s};
    std::chrono::milliseconds command_timeout{20s};
    std::chrono::milliseconds wifi_transition_timeout{8s};
};

bool parse_number(const char* text, unsigned long& result) {
    if (text == nullptr || *text == '\0') return false;
    char* end{};
    errno = 0;
    const auto parsed = std::strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    result = parsed;
    return true;
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto string_value = [&](std::string& target) {
            if (++i >= argc) return false;
            target = argv[i];
            return true;
        };
        auto number_value = [&](unsigned long& target) {
            if (++i >= argc) return false;
            return parse_number(argv[i], target);
        };
        if (argument == "--socket") { if (!string_value(options.socket)) return false; }
        else if (argument == "--wake-lock") { if (!string_value(options.wake_lock)) return false; }
        else if (argument == "--wake-unlock") { if (!string_value(options.wake_unlock)) return false; }
        else if (argument == "--active-wake-locks") {
            if (!string_value(options.active_wake_locks)) return false;
        }
        else if (argument == "--wake-lock-name") {
            if (!string_value(options.wake_lock_name)) return false;
        } else if (argument == "--session-state") {
            if (!string_value(options.session_state)) return false;
        } else if (argument == "--enable-file") {
            if (!string_value(options.enable_file)) return false;
        } else if (argument == "--disable-file") {
            if (!string_value(options.disable_file)) return false;
        } else if (argument == "--inhibit-file") {
            if (!string_value(options.inhibit_file)) return false;
        } else if (argument == "--standby-request") {
            if (!string_value(options.standby_request)) return false;
        } else if (argument == "--standby-freeze") {
            if (!string_value(options.standby_freeze)) return false;
        } else if (argument == "--status-file") {
            if (!string_value(options.status_file)) return false;
        } else if (argument == "--wake-history-file") {
            if (!string_value(options.wake_history_file)) return false;
        } else if (argument == "--resume-probe-file") {
            if (!string_value(options.resume_probe_file)) return false;
        } else if (argument == "--wifi-owner-file") {
            if (!string_value(options.wifi_owner_file)) return false;
        } else if (argument == "--display-tuning-file") {
            if (!string_value(options.display_tuning_file)) return false;
        } else if (argument == "--eink-tuning-preferences") {
            if (!string_value(options.eink_tuning_preferences)) return false;
        } else if (argument == "--wifi-sleep-restore-marker") {
            if (!string_value(options.wifi_sleep_restore_marker)) return false;
        } else if (argument == "--proc-root") {
            if (!string_value(options.proc_root)) return false;
        } else if (argument == "--display-pid") {
            if (!string_value(options.display_pid)) return false;
        } else if (argument == "--vpdd-timeout") {
            if (!string_value(options.vpdd_timeout)) return false;
        } else if (argument == "--wakeup-root") {
            if (!string_value(options.wakeup_root)) return false;
        } else if (argument == "--panel-wakeup-name") {
            if (!string_value(options.panel_wakeup_name)) return false;
        } else if (argument == "--suspend-event") {
            if (!string_value(options.suspend_event)) return false;
        } else if (argument == "--wake-reason") {
            if (!string_value(options.wake_reason)) return false;
        } else if (argument == "--wakesrc") {
            if (!string_value(options.wakesrc)) return false;
        } else if (argument == "--sleep-wakesrc") {
            if (!string_value(options.sleep_wakesrc)) return false;
        } else if (argument == "--runtime-wakesrc") {
            if (!string_value(options.runtime_wakesrc)) return false;
        } else if (argument == "--charger-mode") {
            if (!string_value(options.charger_mode)) return false;
        } else if (argument == "--usb-online") {
            if (!string_value(options.usb_online)) return false;
        } else if (argument == "--systemctl") {
            if (!string_value(options.systemctl)) return false;
        } else if (argument == "--busctl") {
            if (!string_value(options.busctl)) return false;
        } else if (argument == "--network-manager-unit") {
            if (!string_value(options.network_manager_unit)) return false;
        } else if (argument == "--network-manager-wake-lock-name") {
            if (!string_value(options.network_manager_wake_lock_name)) return false;
        } else if (argument == "--runc") {
            if (!string_value(options.runc)) return false;
        } else if (argument == "--container") {
            if (!string_value(options.container)) return false;
        } else if (argument == "--hall-device") {
            if (!string_value(options.hall_device)) return false;
        } else if (argument == "--marker-device") {
            if (!string_value(options.marker_device)) return false;
        } else if (argument == "--socket-gid" || argument == "--guest-uid" ||
                   argument == "--heartbeat-timeout-ms" ||
                   argument == "--screen-heartbeat-timeout-ms" ||
                   argument == "--standby-timeout-ms" ||
                   argument == "--panel-timeout-ms" ||
                   argument == "--resume-grace-ms" ||
                   argument == "--power-wake-grace-ms" ||
                   argument == "--command-timeout-ms" ||
                   argument == "--wifi-transition-timeout-ms") {
            unsigned long parsed{};
            if (!number_value(parsed) || parsed > std::numeric_limits<unsigned>::max())
                return false;
            if (argument == "--socket-gid") options.socket_gid = static_cast<gid_t>(parsed);
            else if (argument == "--guest-uid") options.guest_uid = static_cast<uid_t>(parsed);
            else if (parsed == 0 || parsed > 300'000) return false;
            else if (argument == "--heartbeat-timeout-ms")
                options.heartbeat_timeout = std::chrono::milliseconds(parsed);
            else if (argument == "--screen-heartbeat-timeout-ms")
                options.screen_heartbeat_timeout = std::chrono::milliseconds(parsed);
            else if (argument == "--standby-timeout-ms")
                options.standby_timeout = std::chrono::milliseconds(parsed);
            else if (argument == "--panel-timeout-ms")
                options.panel_timeout = std::chrono::milliseconds(parsed);
            else if (argument == "--resume-grace-ms")
                options.resume_grace = std::chrono::milliseconds(parsed);
            else if (argument == "--power-wake-grace-ms")
                options.power_wake_grace = std::chrono::milliseconds(parsed);
            else if (argument == "--wifi-transition-timeout-ms")
                options.wifi_transition_timeout = std::chrono::milliseconds(parsed);
            else options.command_timeout = std::chrono::milliseconds(parsed);
        } else {
            return false;
        }
    }
    return !options.socket.empty() && !options.hall_device.empty() &&
        !options.marker_device.empty() &&
        options.wake_lock_name.size() <= 128 &&
        !options.network_manager_unit.empty() &&
        !options.network_manager_wake_lock_name.empty() &&
        options.network_manager_wake_lock_name.size() <= 128 &&
        !options.display_tuning_file.empty() &&
        !options.eink_tuning_preferences.empty() &&
        !options.wifi_sleep_restore_marker.empty();
}

/* Android's InputReader and rm-inkd normally share the Elan marker node. Once
 * Android has declared its display non-interactive, neither may receive a pen
 * gesture: rm-inkd can draw directly on the parked panel, while InputReader
 * can otherwise deliver a gesture to an application that becomes visible on
 * wake. Sleepd therefore owns an EVIOCGRAB from the first screen-off edge
 * until the screen is back on and the pen has been out of proximity for a
 * short, stable interval.
 *
 * The production default is the udev-owned marker alias. "none" is accepted
 * only so the unprivileged sleepd state-machine smoke test can exercise the
 * ordering without manufacturing a kernel evdev device; the shipped unit
 * always passes the real node and verify-build enforces that contract. */
class StandbyMarkerGuard {
  public:
    enum class ReleaseResult { released, waiting_for_lift, error };

    explicit StandbyMarkerGuard(std::string device)
        : device_(std::move(device)), simulated_(device_ == "none") {}

    StandbyMarkerGuard(const StandbyMarkerGuard&) = delete;
    StandbyMarkerGuard& operator=(const StandbyMarkerGuard&) = delete;

    ~StandbyMarkerGuard() { force_release(); }

    [[nodiscard]] bool held() const noexcept { return held_; }

    [[nodiscard]] bool acquire() {
        if (held_) return true;
        idle_since_.reset();
        if (simulated_) {
            held_ = true;
            return true;
        }
        fd_ = open_marker();
        if (fd_ < 0) return false;
        int clock_id = CLOCK_MONOTONIC;
        static_cast<void>(::ioctl(fd_, EVIOCSCLOCKID, &clock_id));
        if (::ioctl(fd_, EVIOCGRAB, 1) != 0) {
            const int saved = errno;
            ::close(fd_);
            fd_ = -1;
            errno = saved;
            return false;
        }
        held_ = true;
        drain();
        std::cerr << "sleepd: standby marker grab acquired\n";
        return true;
    }

    [[nodiscard]] ReleaseResult release_if_idle() {
        if (!held_) return ReleaseResult::released;
        if (simulated_) {
            held_ = false;
            idle_since_.reset();
            return ReleaseResult::released;
        }
        drain();
        bool active{};
        if (!contact_active(active)) return ReleaseResult::error;
        if (active) {
            idle_since_.reset();
            return ReleaseResult::waiting_for_lift;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!idle_since_) {
            idle_since_ = now;
            return ReleaseResult::waiting_for_lift;
        }
        // A stable out-of-range interval avoids releasing between the last
        // hover sample and its tool-up report, which would give Android only
        // the tail of a gesture it never saw begin.
        if (now - *idle_since_ < 150ms) return ReleaseResult::waiting_for_lift;
        drain();
        if (!contact_active(active)) return ReleaseResult::error;
        if (active) {
            idle_since_.reset();
            return ReleaseResult::waiting_for_lift;
        }
        if (::ioctl(fd_, EVIOCGRAB, 0) != 0) return ReleaseResult::error;
        ::close(fd_);
        fd_ = -1;
        held_ = false;
        idle_since_.reset();
        std::cerr << "sleepd: standby marker grab released\n";
        return ReleaseResult::released;
    }

    void force_release() noexcept {
        if (fd_ >= 0) {
            if (held_) static_cast<void>(::ioctl(fd_, EVIOCGRAB, 0));
            ::close(fd_);
        }
        fd_ = -1;
        held_ = false;
        idle_since_.reset();
    }

  private:
    [[nodiscard]] int open_marker() const {
        std::array<char, PATH_MAX> resolved{};
        if (::realpath(device_.c_str(), resolved.data()) == nullptr) return -1;
        const std::string target(resolved.data());
        if (target.rfind("/dev/input/event", 0) != 0) {
            errno = EINVAL;
            return -1;
        }
        const int fd = ::open(target.c_str(),
                              O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return -1;
        struct stat status {};
        if (::fstat(fd, &status) != 0) {
            const int saved = errno;
            ::close(fd);
            errno = saved;
            return -1;
        }
        if (!S_ISCHR(status.st_mode)) {
            ::close(fd);
            errno = EINVAL;
            return -1;
        }
        return fd;
    }

    void drain() const noexcept {
        if (fd_ < 0) return;
        std::array<input_event, 32> events{};
        for (;;) {
            const auto count = ::read(fd_, events.data(), sizeof(events));
            if (count > 0) continue;
            if (count < 0 && errno == EINTR) continue;
            break;
        }
    }

    [[nodiscard]] bool contact_active(bool& active) const noexcept {
        constexpr std::size_t bits_per_word = sizeof(unsigned long) * 8U;
        std::array<unsigned long, (KEY_MAX + bits_per_word) / bits_per_word> keys{};
        // EVIOCGKEY returns the positive byte count copied on success, unlike
        // EVIOCGRAB's conventional zero. Only a negative result is failure.
        if (::ioctl(fd_, EVIOCGKEY(sizeof(keys)), keys.data()) < 0) return false;
        const auto set = [&](unsigned code) {
            return (keys[code / bits_per_word] &
                    (1UL << (code % bits_per_word))) != 0;
        };
        active = set(BTN_TOUCH) || set(BTN_TOOL_PEN) || set(BTN_TOOL_RUBBER);
        return true;
    }

    std::string device_;
    bool simulated_{};
    int fd_{-1};
    bool held_{};
    std::optional<std::chrono::steady_clock::time_point> idle_since_;
};

std::optional<std::string> read_line(const std::string& path) {
    std::ifstream input(path);
    std::string value;
    if (!input || !std::getline(input, value)) return std::nullopt;
    if (!value.empty() && value.back() == '\r') value.pop_back();
    return value;
}

std::optional<std::string> read_text(const std::string& path) {
    std::ifstream input(path);
    if (!input) return std::nullopt;
    std::ostringstream contents;
    contents << input.rdbuf();
    if (input.bad()) return std::nullopt;
    return contents.str();
}

std::optional<std::uint64_t> read_unsigned(const std::string& path) {
    const auto value = read_line(path);
    if (!value || value->empty()) return std::nullopt;
    std::uint64_t parsed{};
    const auto [end, error] =
        std::from_chars(value->data(), value->data() + value->size(), parsed, 10);
    if (error != std::errc{} || end != value->data() + value->size()) return std::nullopt;
    return parsed;
}

bool write_kernel_file(const std::string& path, std::string_view value) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t offset{};
    while (offset < value.size()) {
        const auto count = ::write(fd, value.data() + offset, value.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    const int saved = errno;
    ::close(fd);
    errno = saved;
    return offset == value.size();
}

bool write_text_atomic(const std::string& path, std::string_view value) {
    const std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::out | std::ios::trunc);
        output << value;
        if (!output) return false;
    }
    if (::rename(temporary.c_str(), path.c_str()) == 0) return true;
    static_cast<void>(::unlink(temporary.c_str()));
    return false;
}

std::string json_escape(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const unsigned char character : value) {
        switch (character) {
            case '\\': result += "\\\\"; break;
            case '"': result += "\\\""; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (character >= 0x20 && character < 0x7f)
                    result.push_back(static_cast<char>(character));
                else
                    result.push_back('?');
        }
    }
    return result;
}

class Coordinator {
  public:
    explicit Coordinator(Options options)
        : options_(std::move(options)), marker_guard_(options_.marker_device) {}

    int run() {
        if (!block_signals()) {
            std::cerr << "sleepd: cannot block coordinator signals\n";
            return 1;
        }
        if (!open_signal_fd()) return 1;
        if (!open_control_socket()) {
            std::cerr << "sleepd: cannot open control socket: " << std::strerror(errno) << '\n';
            return 1;
        }
        if (!hold_wake_lock()) {
            std::cerr << "sleepd: cannot acquire fail-closed wake lock: "
                      << std::strerror(errno) << '\n';
            return 1;
        }
        // A daemon restart can occur after NetworkManager accepted Sleep(true)
        // but before the kernel entered suspend. Restore its normal state while
        // our fail-closed wake lock is already held; later suspend attempts put
        // it back to sleep only at the final, VBUS-free unlock boundary.
        if (!ensure_network_manager_awake(true))
            std::cerr << "sleepd: cannot restore NetworkManager at startup; "
                         "deep sleep stays locked\n";
        {
            std::lock_guard lock(state_.mutex);
            state_.suspend_events_ready = register_suspend_events();
        }
        worker_ = std::thread([this] { worker_loop(); });
        event_loop();
        if (worker_.joinable()) worker_.join();
        marker_guard_.force_release();
        // Never leave the machine suspendable when its coordinator exits.
        static_cast<void>(hold_wake_lock());
        if (!ensure_network_manager_awake())
            std::cerr << "sleepd: cannot restore NetworkManager while stopping\n";
        publish_status("stopped", "coordinator-exited", panel_state());
        static_cast<void>(::unlink(options_.socket.c_str()));
        if (control_fd_ >= 0) ::close(control_fd_);
        if (prepare_fd_ >= 0) {
            ::close(prepare_fd_);
            ::unlink((options_.socket + ".prepare").c_str());
        }
        if (signal_fd_ >= 0) ::close(signal_fd_);
        if (hall_fd_ >= 0) ::close(hall_fd_);
        return 0;
    }

  private:
    using Clock = std::chrono::steady_clock;

    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        bool stopping{};
        std::optional<bool> screen_off;
        Clock::time_point last_screen_message{};
        std::optional<std::uint32_t> blockers;
        Clock::time_point last_blocker_message{};
        bool suspend_events_ready{};
        bool bridges_quiesced{};
        bool display_restore_needed{};
        bool sleep_wakesources{};
        std::optional<std::string> charger_mode_before_sleep;
        Clock::time_point resume_not_before{};
        // A physical power press is a synchronous host wake edge. Mask a late
        // guest SCREEN_OFF lease during this short window so the transaction
        // it just cancelled cannot immediately quiesce the panel again.
        Clock::time_point power_wake_not_before{};
        std::string last_wake_reason;
        bool hall_wake_pending{};
        bool hall_connected{};
        std::optional<bool> lid_closed;
        std::optional<bool> pen_inserted;
        // True only for a positively classified background RTC resume whose
        // pre-suspend screen, session, VBUS and Wi-Fi ownership were all safe.
        // Unknown state always clears this and wakes host NetworkManager.
        bool background_rtc_resume{};
    } state_;

    struct PanelState {
        bool known{};
        bool ready{};
        std::uint64_t vpdd_timeout_ms{};
        std::uint64_t active_time_ms{};
    };

    Options options_;
    StandbyMarkerGuard marker_guard_;
    bool marker_inkd_stopped_{};
    bool move_standby_blocker_logged_{};
    std::atomic<bool> guest_wifi_sleep_prepared_{false};
    int control_fd_{-1};
    int prepare_fd_{-1};
    int signal_fd_{-1};
    int hall_fd_{-1};
    std::thread worker_;
    std::mutex wake_mutex_;
    std::atomic<bool> wake_lock_held_{false};
    std::mutex network_manager_mutex_;
    bool network_manager_sleeping_{};
    bool network_manager_wake_lock_bridged_{};
    std::atomic<std::uint64_t> network_manager_wake_lock_releases_{0};
    std::atomic<std::uint64_t> stale_charger_repairs_{0};
    std::atomic<std::uint64_t> background_rtc_retained_{0};
    std::atomic<std::uint64_t> resume_probe_generation_{0};
    std::atomic<std::uint64_t> resume_probe_writes_{0};
    rm::android::hall::SwitchTracker hall_switches_;
    Clock::time_point next_hall_open_{};
    bool hall_open_error_reported_{};

    struct TimerAttribution {
        std::string owner;
        uid_t uid{};
        int clock_id{};
        std::uint64_t deadline_ms{};
        std::uint32_t count{};
    };

    struct WakeRecord {
        std::uint64_t generation{};
        std::string reason;
        bool rtc_background{};
        bool network_manager_retained{};
        std::uint64_t probe_generation{};
        Clock::time_point resumed_at{};
        std::optional<std::uint64_t> screen_reply_ms;
        std::optional<std::uint64_t> blocker_reply_ms;
        std::optional<bool> last_screen_off;
        std::optional<std::uint32_t> last_blockers;
        std::uint32_t screen_transitions{};
        std::uint32_t blocker_transitions{};
        std::vector<TimerAttribution> timers;
    };

    std::mutex telemetry_mutex_;
    std::deque<std::string> wake_history_json_;
    std::optional<WakeRecord> pending_wake_;
    std::vector<TimerAttribution> armed_timers_before_suspend_;
    std::uint64_t wake_generation_{};

    static std::uint64_t elapsed_ms(Clock::time_point start,
                                    Clock::time_point end = Clock::now()) {
        if (end <= start) return 0;
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count());
    }

    static bool numeric_name(std::string_view value) {
        return !value.empty() &&
            std::all_of(value.begin(), value.end(), [](unsigned char character) {
                return std::isdigit(character) != 0;
            });
    }

    static std::optional<std::uint64_t> parse_timer_value_ms(std::string_view line) {
        const auto open = line.find('(');
        const auto comma = line.find(',', open == std::string_view::npos ? 0 : open + 1);
        const auto close = line.find(')', comma == std::string_view::npos ? 0 : comma + 1);
        if (open == std::string_view::npos || comma == std::string_view::npos ||
            close == std::string_view::npos)
            return std::nullopt;
        auto parse_component = [](std::string_view text) -> std::optional<std::uint64_t> {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            std::uint64_t result{};
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), result, 10);
            if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
            return result;
        };
        const auto seconds = parse_component(line.substr(open + 1, comma - open - 1));
        const auto nanoseconds = parse_component(line.substr(comma + 1, close - comma - 1));
        if (!seconds || !nanoseconds || *nanoseconds >= 1'000'000'000ULL)
            return std::nullopt;
        constexpr auto max = std::numeric_limits<std::uint64_t>::max();
        if (*seconds > max / 1000ULL) return max;
        return *seconds * 1000ULL + *nanoseconds / 1'000'000ULL;
    }

    std::vector<TimerAttribution> snapshot_armed_wake_timers() const {
        std::vector<TimerAttribution> result;
        std::error_code error;
        std::size_t fdinfo_budget = 8192;
        for (std::filesystem::directory_iterator processes(options_.proc_root, error), end;
             !error && processes != end && fdinfo_budget != 0; processes.increment(error)) {
            const auto pid_name = processes->path().filename().string();
            if (!numeric_name(pid_name)) continue;
            const auto owner_line = read_line(processes->path().string() + "/comm");
            if (!owner_line) continue;
            std::string owner = owner_line->substr(0, 64);
            for (char& character : owner) {
                if (static_cast<unsigned char>(character) < 0x20 || character == '\x7f')
                    character = '?';
            }
            uid_t uid = static_cast<uid_t>(-1);
            std::ifstream status(processes->path().string() + "/status");
            std::string line;
            while (std::getline(status, line)) {
                if (line.rfind("Uid:", 0) != 0) continue;
                std::istringstream values(line.substr(4));
                unsigned long parsed{};
                if (values >> parsed && parsed <= std::numeric_limits<uid_t>::max())
                    uid = static_cast<uid_t>(parsed);
                break;
            }
            if (uid == static_cast<uid_t>(-1)) continue;

            const auto fdinfo_path = processes->path() / "fdinfo";
            std::error_code fd_error;
            for (std::filesystem::directory_iterator fds(fdinfo_path, fd_error), fd_end;
                 !fd_error && fds != fd_end && fdinfo_budget != 0;
                 fds.increment(fd_error), --fdinfo_budget) {
                std::ifstream info(fds->path());
                int clock_id = -1;
                std::optional<std::uint64_t> deadline_ms;
                while (std::getline(info, line)) {
                    if (line.rfind("clockid:", 0) == 0) {
                        std::istringstream value(line.substr(8));
                        value >> clock_id;
                    } else if (line.rfind("it_value:", 0) == 0) {
                        deadline_ms = parse_timer_value_ms(line);
                    }
                }
                // Linux CLOCK_REALTIME_ALARM and CLOCK_BOOTTIME_ALARM are the
                // only timerfd clocks that can wake a suspended machine.
                if ((clock_id != 8 && clock_id != 9) || !deadline_ms || *deadline_ms == 0)
                    continue;
                const auto match = std::find_if(result.begin(), result.end(),
                    [&](const TimerAttribution& item) {
                        return item.owner == owner && item.uid == uid &&
                            item.clock_id == clock_id;
                    });
                if (match != result.end()) {
                    match->deadline_ms = std::min(match->deadline_ms, *deadline_ms);
                    ++match->count;
                } else {
                    result.push_back({owner, uid, clock_id, *deadline_ms, 1});
                }
            }
        }
        std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
            if (left.deadline_ms != right.deadline_ms)
                return left.deadline_ms < right.deadline_ms;
            if (left.uid != right.uid) return left.uid < right.uid;
            return left.owner < right.owner;
        });
        if (result.size() > 16) result.resize(16);
        return result;
    }

    static void write_timer_attribution(std::ostringstream& output,
                                        const std::vector<TimerAttribution>& timers) {
        output << '[';
        bool first = true;
        for (const auto& timer : timers) {
            if (!first) output << ',';
            first = false;
            output << "{\"owner\":\"" << json_escape(timer.owner)
                   << "\",\"uid\":" << timer.uid
                   << ",\"clockId\":" << timer.clock_id
                   << ",\"deadlineMs\":" << timer.deadline_ms
                   << ",\"count\":" << timer.count << '}';
        }
        output << ']';
    }

    std::string serialize_wake_record(const WakeRecord& wake, std::string_view outcome,
                                      std::optional<std::uint64_t> awake_ms) const {
        std::ostringstream output;
        output << "{\"generation\":" << wake.generation
               << ",\"reason\":\"" << json_escape(wake.reason)
               << "\",\"rtcBackground\":" << (wake.rtc_background ? "true" : "false")
               << ",\"networkManagerRetained\":"
               << (wake.network_manager_retained ? "true" : "false")
               << ",\"probeGeneration\":" << wake.probe_generation
               << ",\"screenReplyMs\":";
        if (wake.screen_reply_ms) output << *wake.screen_reply_ms;
        else output << "null";
        output << ",\"blockerReplyMs\":";
        if (wake.blocker_reply_ms) output << *wake.blocker_reply_ms;
        else output << "null";
        output << ",\"screenTransitions\":" << wake.screen_transitions
               << ",\"blockerTransitions\":" << wake.blocker_transitions
               << ",\"outcome\":\"" << json_escape(outcome) << "\",\"awakeMs\":";
        if (awake_ms) output << *awake_ms;
        else output << "null";
        output << ",\"timeToResuspendMs\":";
        if (outcome == "resuspended" && awake_ms) output << *awake_ms;
        else output << "null";
        output << ",\"armedWakeTimers\":";
        write_timer_attribution(output, wake.timers);
        output << '}';
        return output.str();
    }

    void write_wake_history_locked() {
        std::ostringstream output;
        output << "{\"schema\":1,\"privacy\":\"comm-uid-deadline-only\",\"wakes\":[";
        bool first = true;
        for (const auto& record : wake_history_json_) {
            if (!first) output << ',';
            first = false;
            output << record;
        }
        if (pending_wake_) {
            if (!first) output << ',';
            output << serialize_wake_record(*pending_wake_, "pending",
                                            elapsed_ms(pending_wake_->resumed_at));
        }
        output << "]}\n";
        static_cast<void>(write_text_atomic(options_.wake_history_file, output.str()));
    }

    void begin_wake_record(std::string reason, bool rtc_background, bool retained,
                           std::uint64_t probe_generation) {
        std::lock_guard lock(telemetry_mutex_);
        if (pending_wake_) {
            wake_history_json_.push_back(serialize_wake_record(
                *pending_wake_, "superseded", elapsed_ms(pending_wake_->resumed_at)));
        }
        WakeRecord wake;
        wake.generation = ++wake_generation_;
        wake.reason = std::move(reason);
        wake.rtc_background = rtc_background;
        wake.network_manager_retained = retained;
        wake.probe_generation = probe_generation;
        wake.resumed_at = Clock::now();
        wake.timers = armed_timers_before_suspend_;
        pending_wake_ = std::move(wake);
        while (wake_history_json_.size() > 31) wake_history_json_.pop_front();
        write_wake_history_locked();
    }

    void note_lease_reply(rm::android::sleep::MessageKind kind,
                          std::optional<std::uint32_t> blockers, bool screen_off) {
        std::lock_guard lock(telemetry_mutex_);
        if (!pending_wake_) return;
        const auto latency = elapsed_ms(pending_wake_->resumed_at);
        if (kind == rm::android::sleep::MessageKind::blockers && blockers) {
            if (!pending_wake_->blocker_reply_ms) pending_wake_->blocker_reply_ms = latency;
            if (!pending_wake_->last_blockers ||
                *pending_wake_->last_blockers != *blockers) {
                ++pending_wake_->blocker_transitions;
                pending_wake_->last_blockers = blockers;
            }
        } else if (kind == rm::android::sleep::MessageKind::screen) {
            if (!pending_wake_->screen_reply_ms) pending_wake_->screen_reply_ms = latency;
            if (!pending_wake_->last_screen_off ||
                *pending_wake_->last_screen_off != screen_off) {
                ++pending_wake_->screen_transitions;
                pending_wake_->last_screen_off = screen_off;
            }
        }
        write_wake_history_locked();
    }

    void finish_wake_record(std::string_view outcome) {
        std::lock_guard lock(telemetry_mutex_);
        if (!pending_wake_) return;
        wake_history_json_.push_back(serialize_wake_record(
            *pending_wake_, outcome, elapsed_ms(pending_wake_->resumed_at)));
        pending_wake_.reset();
        while (wake_history_json_.size() > 32) wake_history_json_.pop_front();
        write_wake_history_locked();
    }

    std::uint64_t publish_resume_probe() {
        const auto generation = resume_probe_generation_.fetch_add(1) + 1;
        std::ostringstream probe;
        probe << "schema=1\ngeneration=" << generation << "\n";
        if (write_text_atomic(options_.resume_probe_file, probe.str())) {
            resume_probe_writes_.fetch_add(1);
        } else {
            std::cerr << "sleepd: cannot publish guest resume probe\n";
        }
        return generation;
    }

    static bool rtc_alarm_reason(std::string_view lower_reason) {
        // Keep this deliberately narrower than a generic `alarm` match. An
        // unknown wake must restore the host network owner, not inherit the
        // low-power exception intended only for the proven RTC IRQ.
        return lower_reason.find("rtc alarm") != std::string_view::npos;
    }

    bool background_rtc_candidate(std::string_view lower_reason) {
        if (!rtc_alarm_reason(lower_reason) ||
            read_line(options_.session_state).value_or("") != "android" ||
            ::access(options_.inhibit_file.c_str(), F_OK) == 0 ||
            read_line(options_.wifi_owner_file).value_or("") != "guest")
            return false;
        const auto usb_online = read_unsigned(options_.usb_online);
        if (!usb_online || *usb_online != 0) return false;
        {
            std::lock_guard lock(state_.mutex);
            if (!state_.screen_off.value_or(false) || !state_.bridges_quiesced ||
                !state_.display_restore_needed)
                return false;
        }
        return network_manager_sleeping() && network_manager_wake_lock_bridged();
    }

    bool retain_background_rtc_sleep() {
        bool candidate{};
        std::optional<bool> screen_off;
        {
            std::lock_guard lock(state_.mutex);
            candidate = state_.background_rtc_resume;
            screen_off = state_.screen_off;
        }
        if (!candidate) return false;
        const auto usb_online = read_unsigned(options_.usb_online);
        const bool valid = read_line(options_.session_state).value_or("") == "android" &&
            ::access(options_.inhibit_file.c_str(), F_OK) != 0 &&
            read_line(options_.wifi_owner_file).value_or("") == "guest" &&
            usb_online && *usb_online == 0 &&
            (!screen_off || *screen_off) && network_manager_sleeping() &&
            network_manager_wake_lock_bridged();
        if (!valid) {
            std::lock_guard lock(state_.mutex);
            state_.background_rtc_resume = false;
        }
        return valid;
    }

    bool block_signals() {
        sigset_t signals;
        ::sigemptyset(&signals);
        for (const int signal : {SIGINT, SIGTERM, SIGRTMAX - 2, SIGRTMAX - 1, SIGRTMAX})
            ::sigaddset(&signals, signal);
        return ::pthread_sigmask(SIG_BLOCK, &signals, nullptr) == 0;
    }

    bool open_signal_fd() {
        sigset_t signals;
        ::sigemptyset(&signals);
        for (const int signal : {SIGINT, SIGTERM, SIGRTMAX - 2, SIGRTMAX - 1, SIGRTMAX})
            ::sigaddset(&signals, signal);
        signal_fd_ = ::signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
        if (signal_fd_ < 0)
            std::cerr << "sleepd: signalfd: " << std::strerror(errno) << '\n';
        return signal_fd_ >= 0;
    }

    bool open_control_socket() {
        sockaddr_un address{};
        if (options_.socket.size() >= sizeof(address.sun_path)) {
            std::cerr << "sleepd: control socket path is too long\n";
            return false;
        }
        struct stat existing {};
        if (::lstat(options_.socket.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                std::cerr << "sleepd: refusing to replace non-socket " << options_.socket << '\n';
                return false;
            }
            if (::unlink(options_.socket.c_str()) < 0) return false;
        } else if (errno != ENOENT) {
            return false;
        }
        control_fd_ = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (control_fd_ < 0) return false;
        const int pass_credentials = 1;
        if (::setsockopt(control_fd_, SOL_SOCKET, SO_PASSCRED, &pass_credentials,
                         sizeof(pass_credentials)) < 0)
            return false;
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, options_.socket.c_str(), sizeof(address.sun_path) - 1);
        if (::bind(control_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
            std::cerr << "sleepd: bind " << options_.socket << ": " << std::strerror(errno) << '\n';
            return false;
        }
        if (::chown(options_.socket.c_str(), static_cast<uid_t>(-1), options_.socket_gid) < 0 ||
            ::chmod(options_.socket.c_str(), 0660) < 0) {
            std::cerr << "sleepd: cannot secure control socket: " << std::strerror(errno) << '\n';
            return false;
        }
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            const auto path = options_.socket + ".prepare";
            if (path.size() >= sizeof(address.sun_path)) return false;
            if (::lstat(path.c_str(), &existing) == 0) {
                if (!S_ISSOCK(existing.st_mode) || ::unlink(path.c_str()) < 0) return false;
            } else if (errno != ENOENT) return false;
            prepare_fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (prepare_fd_ < 0) return false;
            address = {};
            address.sun_family = AF_UNIX;
            std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
            if (::bind(prepare_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
                ::chown(path.c_str(), static_cast<uid_t>(-1), options_.socket_gid) < 0 ||
                ::chmod(path.c_str(), 0660) < 0 || ::listen(prepare_fd_, 4) < 0) return false;
        }
        return true;
    }

    static constexpr std::size_t kBitsPerLong = sizeof(unsigned long) * 8;
    using SwitchBits =
        std::array<unsigned long, (static_cast<std::size_t>(SW_MAX) + 1 +
                                   kBitsPerLong - 1) /
                                      kBitsPerLong>;

    static bool switch_bit(const SwitchBits& bits, unsigned code) {
        return code <= SW_MAX &&
            (bits[code / kBitsPerLong] & (1UL << (code % kBitsPerLong))) != 0;
    }

    void close_hall_device() {
        if (hall_fd_ >= 0) ::close(hall_fd_);
        hall_fd_ = -1;
        next_hall_open_ = Clock::now() + 1s;
        std::lock_guard lock(state_.mutex);
        state_.hall_connected = false;
        state_.changed.notify_all();
    }

    void dispatch_hall_transition(rm::android::hall::Transition transition) {
        using rm::android::hall::Transition;
        const char* label = nullptr;
        switch (transition) {
            case Transition::none: return;
            case Transition::lid_opened: label = "folio opened"; break;
            case Transition::lid_closed: label = "folio closed"; break;
            case Transition::pen_removed: label = "pen removed"; break;
            case Transition::pen_inserted: label = "pen inserted"; break;
        }
        std::cerr << "sleepd: hall switch: " << label << '\n';
        if (read_line(options_.session_state).value_or("") != "android") return;
        if (transition == Transition::lid_opened || transition == Transition::pen_removed)
            apply_wake_edge(true);
        // Lid close is deliberately left to Android's native SW_LID policy.
        // Pen insertion has no screen-power action.
    }

    void observe_hall_switch(unsigned code, bool value, bool dispatch) {
        rm::android::hall::Transition transition = rm::android::hall::Transition::none;
        if (code == SW_LID) {
            transition = hall_switches_.observe_lid(value);
        } else if (code == SW_PEN_INSERTED) {
            transition = hall_switches_.observe_pen(value);
        } else {
            return;
        }
        {
            std::lock_guard lock(state_.mutex);
            state_.lid_closed = hall_switches_.lid_closed();
            state_.pen_inserted = hall_switches_.pen_inserted();
            state_.changed.notify_all();
        }
        if (dispatch) dispatch_hall_transition(transition);
    }

    struct HallSampleResult {
        bool sampled{};
        bool comparable{};
    };

    struct HallSwitchSnapshot {
        bool lid_closed{};
        bool pen_inserted{};
    };

    std::optional<HallSwitchSnapshot> query_hall_switches() const {
        if (hall_fd_ < 0) return std::nullopt;
        SwitchBits values{};
        if (::ioctl(hall_fd_, EVIOCGSW(sizeof(values)), values.data()) < 0)
            return std::nullopt;
        return HallSwitchSnapshot{switch_bit(values, SW_LID),
                                  switch_bit(values, SW_PEN_INSERTED)};
    }

    HallSampleResult sample_hall_switches(bool dispatch) {
        const auto values = query_hall_switches();
        if (!values) return {};
        const bool comparable = hall_switches_.complete();
        observe_hall_switch(SW_LID, values->lid_closed, dispatch);
        observe_hall_switch(SW_PEN_INSERTED, values->pen_inserted, dispatch);
        return {true, comparable};
    }

    bool open_hall_device(bool immediate = false, bool establish_baseline = true) {
        if (hall_fd_ >= 0) return true;
        const auto now = Clock::now();
        if (!immediate && now < next_hall_open_) return false;
        next_hall_open_ = now + 1s;
        const int fd = ::open(options_.hall_device.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            if (!hall_open_error_reported_) {
                std::cerr << "sleepd: hall device unavailable: " << options_.hall_device
                          << ": " << std::strerror(errno) << '\n';
                hall_open_error_reported_ = true;
            }
            return false;
        }
        SwitchBits capabilities{};
        if (::ioctl(fd, EVIOCGBIT(EV_SW, sizeof(capabilities)), capabilities.data()) < 0 ||
            !switch_bit(capabilities, SW_LID) ||
            !switch_bit(capabilities, SW_PEN_INSERTED)) {
            std::cerr << "sleepd: refusing hall device without SW_LID and SW_PEN_INSERTED: "
                      << options_.hall_device << '\n';
            ::close(fd);
            return false;
        }
        hall_fd_ = fd;
        if (!query_hall_switches()) {
            close_hall_device();
            return false;
        }
        if (establish_baseline) static_cast<void>(sample_hall_switches(false));
        hall_open_error_reported_ = false;
        {
            std::lock_guard lock(state_.mutex);
            state_.hall_connected = true;
            state_.changed.notify_all();
        }
        std::cerr << "sleepd: observing " << options_.hall_device
                  << " (SW_LID + SW_PEN_INSERTED)\n";
        return true;
    }

    bool discard_pending_hall_events() {
        std::array<input_event, 32> events{};
        while (hall_fd_ >= 0) {
            const auto count = ::read(hall_fd_, events.data(), sizeof(events));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            if (count <= 0 || count % static_cast<ssize_t>(sizeof(input_event)) != 0) {
                close_hall_device();
                return false;
            }
        }
        return false;
    }

    void receive_hall_events() {
        std::array<input_event, 32> events{};
        while (hall_fd_ >= 0) {
            const auto count = ::read(hall_fd_, events.data(), sizeof(events));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (count <= 0 || count % static_cast<ssize_t>(sizeof(input_event)) != 0) {
                close_hall_device();
                return;
            }
            const auto event_count = static_cast<std::size_t>(count) / sizeof(input_event);
            for (std::size_t index = 0; index < event_count; ++index) {
                const auto& event = events[index];
                if (event.type == EV_SW)
                    observe_hall_switch(event.code, event.value != 0, true);
            }
        }
    }

    bool register_suspend_events() const {
        const bool ready = write_kernel_file(options_.suspend_event, std::to_string(::getpid()));
        if (!ready)
            std::cerr << "sleepd: suspend-event registration unavailable; deep sleep stays locked\n";
        return ready;
    }

    bool hold_wake_lock_locked() {
        if (wake_lock_held_.load()) return true;
        if (!write_kernel_file(options_.wake_lock, options_.wake_lock_name)) return false;
        wake_lock_held_.store(true);
        return true;
    }

    bool hold_wake_lock() {
        std::lock_guard lock(wake_mutex_);
        return hold_wake_lock_locked();
    }

    void apply_wake_edge(bool inject_guest_wakeup) {
        bool cancel_standby = false;
        {
            // Physical wake sources must invalidate panel shutdown before a
            // delayed guest SCREEN_OFF lease can finish the old transaction.
            // Keep the same wake -> state order as release_if_still_eligible.
            std::lock_guard wake_lock(wake_mutex_);
            if (!hold_wake_lock_locked())
                std::cerr << "sleepd: synchronous wake-lock acquire failed\n";
            std::lock_guard state_lock(state_.mutex);
            const auto now = Clock::now();
            state_.screen_off = false;
            state_.last_screen_message = now;
            state_.power_wake_not_before = now + options_.power_wake_grace;
            state_.background_rtc_resume = false;
            if (inject_guest_wakeup) state_.hall_wake_pending = true;
            cancel_standby = state_.display_restore_needed;
            state_.changed.notify_all();
        }
        if (cancel_standby) static_cast<void>(request_standby("clear"));
        finish_wake_record(inject_guest_wakeup ? "hall-wake" : "interactive-wake");
    }

    void stop_fail_closed() {
        // Use the same wake -> state ordering as the final unlock and control
        // edges. Otherwise the worker can release a freshly reacquired lock
        // against the last eligible lease snapshot while shutdown begins.
        std::lock_guard wake_lock(wake_mutex_);
        if (!hold_wake_lock_locked())
            std::cerr << "sleepd: cannot retain wake lock while stopping\n";
        std::lock_guard state_lock(state_.mutex);
        state_.stopping = true;
        state_.changed.notify_all();
    }

    // Deep sleep is on unless this device asked otherwise. The suspend path
    // has been exercised attended across many cycles, so an acknowledgement
    // file no longer has to turn it on; the opt-out marker turns it off, and
    // living on /home it survives image redeploys and slot rewrites.
    bool deep_sleep_enabled() const {
        return ::access(options_.disable_file.c_str(), F_OK) != 0;
    }

    rm::android::sleep::Inputs inputs(const PanelState& panel) {
        rm::android::sleep::Inputs result;
        result.session_android = read_line(options_.session_state).value_or("") == "android";
        result.deep_sleep_enabled = deep_sleep_enabled();
        result.inhibited = ::access(options_.inhibit_file.c_str(), F_OK) == 0;
        const auto now = Clock::now();
        {
            std::lock_guard lock(state_.mutex);
            result.screen_known = state_.screen_off.has_value();
            result.screen_heartbeat_fresh = result.screen_known &&
                now - state_.last_screen_message <= options_.screen_heartbeat_timeout;
            result.screen_off = state_.screen_off.value_or(false);
            if (now < state_.power_wake_not_before) {
                result.screen_known = true;
                result.screen_heartbeat_fresh = true;
                result.screen_off = false;
            }
            result.guest_known = state_.blockers.has_value();
            result.guest_blockers = state_.blockers.value_or(0);
            result.heartbeat_fresh = result.guest_known &&
                now - state_.last_blocker_message <= options_.heartbeat_timeout;
            result.suspend_events_ready = state_.suspend_events_ready;
            result.bridges_quiesced = state_.bridges_quiesced;
        }
        result.panel_ready = panel.known && panel.ready;
        return result;
    }

    enum class UnlockResult { released, ineligible, error };

    UnlockResult release_if_still_eligible(PanelState& panel) {
        // Serialize the final policy read and unlock with synchronous blocker
        // and screen-on messages. Without this, an edge could observe the lock
        // already held, then the worker could release it using stale state.
        std::lock_guard wake_lock(wake_mutex_);
        panel = panel_state();
        if (!rm::android::sleep::assess(inputs(panel)).may_suspend) {
            return hold_wake_lock_locked() ? UnlockResult::ineligible
                                           : UnlockResult::error;
        }
        const auto usb_online = read_unsigned(options_.usb_online);
        const auto charger_lock = named_wake_lock_active("udev.charger");
        const auto network_lock =
            named_wake_lock_active(options_.network_manager_wake_lock_name);
        if (!usb_online || !charger_lock || !network_lock) return UnlockResult::error;
        if (*usb_online != 0 || *charger_lock || *network_lock) {
            return hold_wake_lock_locked() ? UnlockResult::ineligible
                                           : UnlockResult::error;
        }
        if (!wake_lock_held_.load()) return UnlockResult::released;
        if (!write_kernel_file(options_.wake_unlock, options_.wake_lock_name))
            return UnlockResult::error;
        wake_lock_held_.store(false);
        return UnlockResult::released;
    }

    bool stopped() {
        std::lock_guard lock(state_.mutex);
        return state_.stopping;
    }

    void wait_for_change(std::chrono::milliseconds duration) {
        std::unique_lock lock(state_.mutex);
        state_.changed.wait_for(lock, duration);
    }

    struct CommandResult {
        bool success{};
        std::string output;
    };

    CommandResult run_command_capture(const std::vector<std::string>& arguments) const {
        if (arguments.empty()) return {};
        int output_pipe[2]{};
        if (::pipe2(output_pipe, O_CLOEXEC) != 0) return {};
        const pid_t child = ::fork();
        if (child < 0) {
            ::close(output_pipe[0]);
            ::close(output_pipe[1]);
            return {};
        }
        if (child == 0) {
            ::close(output_pipe[0]);
            sigset_t empty;
            ::sigemptyset(&empty);
            ::pthread_sigmask(SIG_SETMASK, &empty, nullptr);
            const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0) {
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(null_fd, STDERR_FILENO);
            }
            if (::dup2(output_pipe[1], STDOUT_FILENO) < 0) _exit(127);
            ::close(output_pipe[1]);
            std::vector<char*> argv;
            argv.reserve(arguments.size() + 1);
            for (const auto& argument : arguments)
                argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            ::execv(argv.front(), argv.data());
            _exit(127);
        }
        ::close(output_pipe[1]);
        const int flags = ::fcntl(output_pipe[0], F_GETFL, 0);
        if (flags < 0 || ::fcntl(output_pipe[0], F_SETFL, flags | O_NONBLOCK) != 0) {
            static_cast<void>(::kill(child, SIGKILL));
            int status{};
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            ::close(output_pipe[0]);
            return {};
        }

        CommandResult result;
        auto drain_output = [&] {
            std::array<char, 512> buffer{};
            for (;;) {
                const auto count = ::read(output_pipe[0], buffer.data(), buffer.size());
                if (count > 0) {
                    constexpr std::size_t output_limit = 4096;
                    const auto available = result.output.size() < output_limit
                        ? output_limit - result.output.size() : 0;
                    result.output.append(buffer.data(),
                        std::min<std::size_t>(static_cast<std::size_t>(count), available));
                    continue;
                }
                if (count < 0 && errno == EINTR) continue;
                break;
            }
        };
        const auto deadline = Clock::now() + options_.command_timeout;
        int status{};
        while (Clock::now() < deadline) {
            drain_output();
            const auto waited = ::waitpid(child, &status, WNOHANG);
            if (waited == child) {
                drain_output();
                ::close(output_pipe[0]);
                result.success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
                return result;
            }
            if (waited < 0 && errno != EINTR) {
                ::close(output_pipe[0]);
                return result;
            }
            std::this_thread::sleep_for(20ms);
        }
        // Kill only the wedged command client. The coordinator's fail-closed
        // wake lock remains held while the caller handles the failed query.
        static_cast<void>(::kill(child, SIGTERM));
        std::this_thread::sleep_for(100ms);
        if (::waitpid(child, &status, WNOHANG) == 0) static_cast<void>(::kill(child, SIGKILL));
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        drain_output();
        ::close(output_pipe[0]);
        return result;
    }

    bool run_command(const std::vector<std::string>& arguments) const {
        if (arguments.empty()) return false;
        const pid_t child = ::fork();
        if (child < 0) return false;
        if (child == 0) {
            sigset_t empty;
            ::sigemptyset(&empty);
            ::pthread_sigmask(SIG_SETMASK, &empty, nullptr);
            const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0) {
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(null_fd, STDOUT_FILENO);
                ::dup2(null_fd, STDERR_FILENO);
            }
            std::vector<char*> argv;
            argv.reserve(arguments.size() + 1);
            for (const auto& argument : arguments)
                argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            ::execv(argv.front(), argv.data());
            _exit(127);
        }
        const auto deadline = Clock::now() + options_.command_timeout;
        int status{};
        while (Clock::now() < deadline) {
            const auto waited = ::waitpid(child, &status, WNOHANG);
            if (waited == child) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (waited < 0 && errno != EINTR) return false;
            std::this_thread::sleep_for(20ms);
        }
        static_cast<void>(::kill(child, SIGTERM));
        std::this_thread::sleep_for(100ms);
        if (::waitpid(child, &status, WNOHANG) == 0) static_cast<void>(::kill(child, SIGKILL));
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        return false;
    }

    bool keep_wifi_awake_during_sleep() const {
        const auto tuning = read_text(options_.display_tuning_file);
        constexpr std::string_view host_key{"keep_wifi_awake_during_sleep="};
        if (tuning && tuning->find(host_key) != std::string::npos)
            return rm::android::parse_display_tuning(*tuning)
                .keep_wifi_awake_during_sleep;

        // Data images created before the host-control role split can retain
        // E-Ink Center under android.uid.system. The hardened broker correctly
        // refuses that shared identity because its permission GIDs are a union
        // of every system-UID package. Keep this one non-privileged user policy
        // upgradeable without weakening broker authorization: SharedPreferences
        // is still private to the platform-signed app inside Android, and the
        // host reads only this exact boolean when the modern tuning field has
        // never been published. Missing, malformed, or ambiguous data fails to
        // the battery-saving default.
        const auto preferences = read_text(options_.eink_tuning_preferences);
        if (!preferences) return false;
        constexpr std::string_view preference_name{
            "name=\"keepWifiAwakeDuringSleep\""};
        const auto name = preferences->find(preference_name);
        if (name == std::string::npos) return false;
        const auto tag_begin = preferences->rfind("<boolean", name);
        const auto tag_end = preferences->find('>', name);
        if (tag_begin == std::string::npos || tag_end == std::string::npos ||
            tag_end - tag_begin > 512)
            return false;
        const std::string_view tag(preferences->data() + tag_begin,
                                   tag_end - tag_begin);
        if (tag.find("value=\"false\"") != std::string_view::npos) return false;
        return tag.find("value=\"true\"") != std::string_view::npos;
    }

    bool wifi_restore_pending() const {
        return ::access(options_.wifi_sleep_restore_marker.c_str(), F_OK) == 0;
    }

    bool sync_wifi_marker_directory() const {
        const auto directory =
            std::filesystem::path(options_.wifi_sleep_restore_marker).parent_path();
        if (directory.empty()) return true;
        const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return false;
        const bool synced = ::fsync(fd) == 0;
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return synced;
    }

    bool create_wifi_restore_marker() const {
        const auto directory =
            std::filesystem::path(options_.wifi_sleep_restore_marker).parent_path();
        std::error_code error;
        if (!directory.empty()) std::filesystem::create_directories(directory, error);
        if (error || !write_text_atomic(options_.wifi_sleep_restore_marker,
                                        "schema=1\nrestore=enabled\n"))
            return false;
        if (::chmod(options_.wifi_sleep_restore_marker.c_str(), 0600) != 0)
            return false;
        return sync_wifi_marker_directory();
    }

    bool clear_wifi_restore_marker() const {
        if (::unlink(options_.wifi_sleep_restore_marker.c_str()) != 0 && errno != ENOENT)
            return false;
        return sync_wifi_marker_directory();
    }

    std::optional<bool> guest_wifi_enabled() const {
        if (read_line(options_.wifi_owner_file).value_or("") != "guest")
            return std::nullopt;
        auto result = run_command_capture(
            {options_.runc, "exec", options_.container, "/system/bin/settings",
             "get", "global", "wifi_on"});
        if (!result.success) return std::nullopt;
        while (!result.output.empty() &&
               std::isspace(static_cast<unsigned char>(result.output.back())))
            result.output.pop_back();
        std::size_t start{};
        while (start < result.output.size() &&
               std::isspace(static_cast<unsigned char>(result.output[start])))
            ++start;
        const std::string_view value(result.output.data() + start,
                                     result.output.size() - start);
        unsigned parsed{};
        const auto [end, parse_error] =
            std::from_chars(value.data(), value.data() + value.size(), parsed, 10);
        if (parse_error != std::errc{} || end != value.data() + value.size() || parsed > 3)
            return std::nullopt;
        return parsed != 0;
    }

    bool wait_for_guest_wifi(bool enabled) const {
        const auto deadline = Clock::now() + options_.wifi_transition_timeout;
        do {
            const auto current = guest_wifi_enabled();
            if (current && *current == enabled) return true;
            std::this_thread::sleep_for(100ms);
        } while (Clock::now() < deadline);
        return false;
    }

    bool set_guest_wifi_enabled(bool enabled) const {
        const bool command_succeeded = run_command(
            {options_.runc, "exec", options_.container, "/system/bin/svc", "wifi",
             enabled ? "enable" : "disable"});
        if (!command_succeeded)
            std::cerr << "sleepd: Android Wi-Fi "
                      << (enabled ? "enable" : "disable")
                      << " command failed; verifying radio state\n";
        return wait_for_guest_wifi(enabled);
    }

    bool prepare_guest_wifi_for_standby() {
        if (keep_wifi_awake_during_sleep()) {
            // This also heals a persisted marker if policy changed between a
            // daemon restart and the next worker pass.
            return !wifi_restore_pending() || restore_guest_wifi_after_wake();
        }
        const auto enabled = guest_wifi_enabled();
        if (!enabled) return false;
        if (wifi_restore_pending()) {
            // A marker written before a daemon restart means the original
            // state was on. Keep the radio disabled for the same standby.
            return !*enabled || set_guest_wifi_enabled(false);
        }
        if (!*enabled) return true;

        // Persist intent before changing Android state. If sleepd, the guest,
        // or the host restarts after this point, an attended wake can still
        // restore exactly the state the user had before standby.
        if (!create_wifi_restore_marker()) return false;
        if (set_guest_wifi_enabled(false)) {
            std::cerr << "sleepd: disabled Android Wi-Fi for standby\n";
            return true;
        }

        std::cerr << "sleepd: Android Wi-Fi did not turn off; rolling back\n";
        const auto current = guest_wifi_enabled();
        if (current && *current) static_cast<void>(clear_wifi_restore_marker());
        else if (set_guest_wifi_enabled(true))
            static_cast<void>(clear_wifi_restore_marker());
        return false;
    }

    bool restore_guest_wifi_after_wake() {
        if (!wifi_restore_pending()) return true;
        const auto enabled = guest_wifi_enabled();
        if (!enabled) return false;
        if (!*enabled && !set_guest_wifi_enabled(true)) return false;
        if (!clear_wifi_restore_marker()) return false;
        std::cerr << "sleepd: restored Android Wi-Fi after attended wake\n";
        return true;
    }

    bool systemctl(std::string_view action,
                   std::initializer_list<std::string_view> units) const {
        std::vector<std::string> command{options_.systemctl, std::string(action)};
        for (const auto unit : units) command.emplace_back(unit);
        return run_command(command);
    }

    std::optional<std::vector<std::string>> active_wake_locks() const {
        std::ifstream input(options_.active_wake_locks);
        if (!input) return std::nullopt;
        std::ostringstream contents;
        contents << input.rdbuf();
        if (input.bad()) return std::nullopt;
        std::istringstream words(contents.str());
        std::vector<std::string> result;
        std::string word;
        while (words >> word) result.push_back(std::move(word));
        return result;
    }

    std::optional<bool> named_wake_lock_active(std::string_view name) const {
        const auto active = active_wake_locks();
        if (!active) return std::nullopt;
        return std::find(active->begin(), active->end(), name) != active->end();
    }

    bool call_network_manager_sleep(bool sleeping) const {
        return run_command({options_.busctl, "call", "org.freedesktop.NetworkManager",
                            "/org/freedesktop/NetworkManager",
                            "org.freedesktop.NetworkManager", "Sleep", "b",
                            sleeping ? "true" : "false"});
    }

    bool network_manager_active() const {
        return systemctl("is-active", {options_.network_manager_unit});
    }

    bool ensure_network_manager_wake_lock_locked() {
        const auto active =
            named_wake_lock_active(options_.network_manager_wake_lock_name);
        if (!active) return false;
        if (*active) return true;
        if (!write_kernel_file(options_.wake_lock,
                               options_.network_manager_wake_lock_name))
            return false;

        const auto deadline = Clock::now() + 500ms;
        while (Clock::now() < deadline) {
            const auto restored =
                named_wake_lock_active(options_.network_manager_wake_lock_name);
            if (!restored) return false;
            if (*restored) return true;
            std::this_thread::sleep_for(25ms);
        }
        return false;
    }

    bool ensure_network_manager_awake_locked(bool force) {
        if (!force && !network_manager_sleeping_ &&
            !network_manager_wake_lock_bridged_)
            return true;
        if (!network_manager_active()) {
            network_manager_sleeping_ = false;
            network_manager_wake_lock_bridged_ = false;
            return true;
        }

        const bool owned_sleep =
            network_manager_sleeping_ || network_manager_wake_lock_bridged_;
        const bool acknowledged = call_network_manager_sleep(false);
        const auto active_before_repair =
            named_wake_lock_active(options_.network_manager_wake_lock_name);
        if (!active_before_repair) return false;
        if (!ensure_network_manager_wake_lock_locked()) return false;

        if (!acknowledged) {
            // NetworkManager reports its idempotent "Already awake" result as
            // a D-Bus error. With no sleep transaction owned by this daemon,
            // that is the expected startup state rather than a failed restore.
            // If we did own one, its named kernel blocker returning is equally
            // conclusive that another actor already woke NetworkManager. A
            // blocker that *we* just repaired is fail-closed, but cannot prove
            // the D-Bus state changed; leave the transaction owned and retry.
            if (owned_sleep && !*active_before_repair) return false;
        }
        network_manager_sleeping_ = false;
        network_manager_wake_lock_bridged_ = false;
        return true;
    }

    bool ensure_network_manager_awake(bool force = false) {
        std::lock_guard lock(network_manager_mutex_);
        return ensure_network_manager_awake_locked(force);
    }

    enum class NetworkManagerSleepResult { ready, usb_connected, error };

    NetworkManagerSleepResult prepare_network_manager_sleep() {
        // NetworkManager owns the USB network used as the recovery/SSH
        // lifeline. Never ask it to sleep while VBUS is present: udev.charger
        // already keeps kernel autosleep blocked in that state, and dropping
        // the management plane would gain no power while making the device
        // unreachable. An unreadable cable signal is equally fail-closed.
        const auto usb_online = read_unsigned(options_.usb_online);
        if (!usb_online) {
            static_cast<void>(ensure_network_manager_awake());
            return NetworkManagerSleepResult::error;
        }
        if (*usb_online != 0) {
            static_cast<void>(ensure_network_manager_awake());
            return NetworkManagerSleepResult::usb_connected;
        }

        std::lock_guard lock(network_manager_mutex_);
        if (network_manager_sleeping_ && network_manager_wake_lock_bridged_)
            return NetworkManagerSleepResult::ready;
        // Warm session switching normally stops NetworkManager completely. In
        // that case there is no host network owner. A lock left behind by a
        // dead instance is safe to clear at the same VBUS-free boundary below.
        const bool manager_active = network_manager_active();
        if (manager_active) {
            if (!network_manager_sleeping_ && !call_network_manager_sleep(true))
                return NetworkManagerSleepResult::error;
            network_manager_sleeping_ = true;
        }

        // Sleep(true) is a request, not proof that NetworkManager released its
        // kernel blocker. Stock 3.28 keeps its lifetime `networkmanager` name
        // active even after the D-Bus transition has completed, so first give
        // it a short chance to self-release, then bridge that one known lock.
        // Our own fail-closed lock remains held throughout this transaction.
        const auto deadline = Clock::now() + 250ms;
        while (Clock::now() < deadline) {
            const auto online = read_unsigned(options_.usb_online);
            if (!online) {
                static_cast<void>(ensure_network_manager_awake_locked(false));
                return NetworkManagerSleepResult::error;
            }
            if (*online != 0) {
                static_cast<void>(ensure_network_manager_awake_locked(false));
                return NetworkManagerSleepResult::usb_connected;
            }
            const auto active =
                named_wake_lock_active(options_.network_manager_wake_lock_name);
            if (active && !*active) return NetworkManagerSleepResult::ready;
            if (!active) break;
            std::this_thread::sleep_for(50ms);
        }

        // Match the stale-charger repair's physical guard. Never suppress the
        // USB manager's blocker on a cable edge, even if it races Sleep(true).
        for (int sample = 0; sample < 2; ++sample) {
            const auto online = read_unsigned(options_.usb_online);
            if (!online) {
                static_cast<void>(ensure_network_manager_awake_locked(false));
                return NetworkManagerSleepResult::error;
            }
            if (*online != 0) {
                static_cast<void>(ensure_network_manager_awake_locked(false));
                return NetworkManagerSleepResult::usb_connected;
            }
            if (sample == 0) std::this_thread::sleep_for(50ms);
        }

        const auto active =
            named_wake_lock_active(options_.network_manager_wake_lock_name);
        if (!active) {
            static_cast<void>(ensure_network_manager_awake_locked(false));
            return NetworkManagerSleepResult::error;
        }
        if (!*active) return NetworkManagerSleepResult::ready;

        // Record ownership before the write so every error/cable-race path
        // knows it must re-arm the blocker while waking NetworkManager.
        network_manager_wake_lock_bridged_ = manager_active;
        if (!write_kernel_file(options_.wake_unlock,
                               options_.network_manager_wake_lock_name)) {
            static_cast<void>(ensure_network_manager_awake_locked(false));
            return NetworkManagerSleepResult::error;
        }

        const auto release_deadline = Clock::now() + 500ms;
        while (Clock::now() < release_deadline) {
            const auto online = read_unsigned(options_.usb_online);
            if (!online || *online != 0) {
                const bool restored = ensure_network_manager_awake_locked(false);
                if (!online || !restored) return NetworkManagerSleepResult::error;
                return NetworkManagerSleepResult::usb_connected;
            }
            const auto still_active =
                named_wake_lock_active(options_.network_manager_wake_lock_name);
            if (!still_active) {
                static_cast<void>(ensure_network_manager_awake_locked(false));
                return NetworkManagerSleepResult::error;
            }
            if (!*still_active) {
                network_manager_wake_lock_releases_.fetch_add(1);
                std::cerr << "sleepd: released NetworkManager wake lock after "
                             "Sleep(true) while VBUS remained offline\n";
                return NetworkManagerSleepResult::ready;
            }
            std::this_thread::sleep_for(25ms);
        }

        static_cast<void>(ensure_network_manager_awake_locked(false));
        return NetworkManagerSleepResult::error;
    }

    bool network_manager_sleeping() {
        std::lock_guard lock(network_manager_mutex_);
        return network_manager_sleeping_;
    }

    bool network_manager_wake_lock_bridged() {
        std::lock_guard lock(network_manager_mutex_);
        return network_manager_wake_lock_bridged_;
    }

    enum class ChargerLockResult { ready, usb_connected, error };

    ChargerLockResult reconcile_charger_wake_lock() {
        // 43-charger.rules owns this plain named lock from
        // POWER_SUPPLY_ONLINE edges. If an unplug uevent is lost, the sysfs
        // truth says VBUS=0 while udev.charger remains active forever. Confirm
        // absence twice before repairing that one known owner; never release
        // an unknown process-owned wake lock here.
        const auto first = read_unsigned(options_.usb_online);
        if (!first) return ChargerLockResult::error;
        if (*first != 0) return ChargerLockResult::usb_connected;
        std::this_thread::sleep_for(50ms);
        const auto second = read_unsigned(options_.usb_online);
        if (!second) return ChargerLockResult::error;
        if (*second != 0) return ChargerLockResult::usb_connected;

        constexpr std::string_view charger_lock = "udev.charger";
        const auto active = named_wake_lock_active(charger_lock);
        if (!active) return ChargerLockResult::error;
        if (!*active) return ChargerLockResult::ready;
        if (!write_kernel_file(options_.wake_unlock, charger_lock))
            return ChargerLockResult::error;

        const auto deadline = Clock::now() + 500ms;
        while (Clock::now() < deadline) {
            const auto online = read_unsigned(options_.usb_online);
            if (!online) return ChargerLockResult::error;
            if (*online != 0) return ChargerLockResult::usb_connected;
            const auto still_active = named_wake_lock_active(charger_lock);
            if (!still_active) return ChargerLockResult::error;
            if (!*still_active) {
                stale_charger_repairs_.fetch_add(1);
                std::cerr << "sleepd: released stale udev.charger wake lock "
                             "while VBUS remained offline\n";
                return ChargerLockResult::ready;
            }
            std::this_thread::sleep_for(25ms);
        }
        return ChargerLockResult::error;
    }

    static bool safe_wakesrc_word(std::string_view word) {
        return !word.empty() && word.size() <= 128 &&
            std::all_of(word.begin(), word.end(), [](unsigned char character) {
                return std::isalnum(character) || character == '-' || character == '_' ||
                       character == '.' || character == ':';
            });
    }

    bool configure_wakesources(
        const std::string& list_path,
        std::span<const std::string_view> required_sources = {}) const {
        std::ifstream input(list_path);
        std::vector<std::string> sources;
        std::string line;
        std::string word;
        while (std::getline(input, line)) {
            if (const auto comment = line.find('#'); comment != std::string::npos)
                line.erase(comment);
            std::istringstream words(line);
            while (words >> word) {
                if (!safe_wakesrc_word(word) || sources.size() >= 128) return false;
                sources.push_back(word);
            }
        }
        if (!input.eof() || sources.empty()) return false;

        // Validate every port-owned source before mutating the active policy.
        // This keeps an unexpected kernel/device mismatch fail-closed without
        // first disabling the currently working runtime wake sources.
        for (const auto source : required_sources) {
            if (!safe_wakesrc_word(source)) return false;
            const auto wakeup = wakeup_source_directory(source);
            if (!wakeup) {
                std::cerr << "sleepd: required sleep wake source is unavailable: "
                          << source << '\n';
                return false;
            }
            const bool already_listed =
                std::any_of(sources.begin(), sources.end(), [&](const auto& candidate) {
                    return candidate == source;
                });
            if (!already_listed) {
                if (sources.size() >= 128) return false;
                sources.emplace_back(source);
            }
        }
        if (!run_command({options_.wakesrc, "disable", "all"})) return false;
        std::vector<std::string> enable{options_.wakesrc, "enable"};
        enable.insert(enable.end(), sources.begin(), sources.end());
        if (!run_command(enable)) return false;

        // syspowerwakesrc returning success is not sufficient evidence that a
        // source stayed armed. Confirm the kernel-visible state before sleep.
        for (const auto source : required_sources) {
            const auto wakeup = wakeup_source_directory(source);
            const auto state = wakeup
                ? read_line(*wakeup + "/device/power/wakeup")
                : std::nullopt;
            if (!state || *state != "enabled") {
                std::cerr << "sleepd: required sleep wake source did not enable: "
                          << source << '\n';
                return false;
            }
        }
        return true;
    }

    void restore_runtime_wakesources() {
        bool restore{};
        std::optional<std::string> charger_mode;
        {
            std::lock_guard lock(state_.mutex);
            restore = state_.sleep_wakesources;
            charger_mode = state_.charger_mode_before_sleep;
        }
        if (restore) {
            if (!configure_wakesources(options_.runtime_wakesrc)) {
                std::cerr << "sleepd: failed to restore runtime wake sources\n";
            } else {
                std::lock_guard lock(state_.mutex);
                state_.sleep_wakesources = false;
            }
        }
        if (charger_mode) {
            if (!write_kernel_file(options_.charger_mode, *charger_mode)) {
                std::cerr << "sleepd: failed to restore charger mode\n";
            } else {
                std::lock_guard lock(state_.mutex);
                state_.charger_mode_before_sleep.reset();
            }
        }
    }

    void prepare_charger_mode() {
        {
            std::lock_guard lock(state_.mutex);
            if (state_.charger_mode_before_sleep) return;
        }
        const auto previous = read_line(options_.charger_mode);
        if (!previous || !write_kernel_file(options_.charger_mode, "Charger")) return;
        std::lock_guard lock(state_.mutex);
        state_.charger_mode_before_sleep = *previous;
    }

    bool request_standby(std::string_view state) const {
        return write_text_atomic(options_.standby_request, std::string(state) + "\n");
    }

    bool release_move_standby_base() const {
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            std::error_code failure;
            const bool removed = std::filesystem::remove(
                options_.standby_freeze, failure);
            if (failure) {
                std::cerr << "sleepd: cannot release Move standby-base latch: "
                          << failure.message() << '\n';
                return false;
            }
            if (removed)
                std::cerr << "sleepd: released Move standby-base latch before display restart\n";
        }
        return true;
    }

    bool display_restore_needed() {
        std::lock_guard lock(state_.mutex);
        return state_.display_restore_needed;
    }

    bool can_quiesce() {
        const PanelState ignored{};
        return rm::android::sleep::assess(inputs(ignored)).may_quiesce;
    }

    bool standby_paint_still_valid() {
        const PanelState ignored{};
        const auto current = inputs(ignored);
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            // Once Move has accepted a fresh screen-off edge, temporary
            // SystemSuspend blockers must not cancel and replay the visible
            // standby transaction. Those blockers decide whether the kernel
            // may suspend; they do not make the screen interactive again. A
            // real screen-on edge or a stale/unknown lifecycle still aborts.
            if (current.guest_known && current.guest_blockers != 0 &&
                !move_standby_blocker_logged_) {
                std::cerr << "sleepd: Move standby paint retained across temporary "
                             "SystemSuspend blocker\n";
                move_standby_blocker_logged_ = true;
            }
            return current.session_android && current.screen_known &&
                current.screen_heartbeat_fresh && current.screen_off;
        }
        return rm::android::sleep::assess(current).may_quiesce;
    }

    bool wait_for_standby_ack() {
        const auto deadline = Clock::now() + options_.standby_timeout;
        while (Clock::now() < deadline) {
            if (!standby_paint_still_valid() || stopped()) return false;
            if (::access(options_.standby_request.c_str(), F_OK) < 0 && errno == ENOENT)
                return true;
            wait_for_change(50ms);
        }
        return false;
    }

    std::optional<std::string> wakeup_source_directory(
        std::string_view source_name) const {
        std::error_code error;
        for (std::filesystem::directory_iterator entries(options_.wakeup_root, error), end;
             !error && entries != end; entries.increment(error)) {
            if (read_line(entries->path().string() + "/name").value_or("") ==
                source_name)
                return entries->path().string();
        }
        return std::nullopt;
    }

    std::optional<std::string> panel_wakeup_directory() const {
        return wakeup_source_directory(options_.panel_wakeup_name);
    }

    PanelState panel_state() const {
        PanelState result;
        const auto wakeup = panel_wakeup_directory();
        if (!wakeup) return result;
        // active_time_ms is cumulative on the stock kernel; it does not fall
        // back to zero when the wakeup source relaxes. Two samples tell us the
        // useful fact: whether G2194 is still accumulating active time now.
        const auto active_before = read_unsigned(*wakeup + "/active_time_ms");
        if (!active_before) return result;
        std::this_thread::sleep_for(25ms);
        const auto active_after = read_unsigned(*wakeup + "/active_time_ms");
        const auto timeout = read_unsigned(options_.vpdd_timeout);
        if (!active_after || !timeout) return result;
        result.known = true;
        result.vpdd_timeout_ms = *timeout;
        result.active_time_ms = *active_after;
        result.ready = *timeout == 0 && *active_after == *active_before;
        return result;
    }

    bool suppress_marker_input() {
        if (!marker_inkd_stopped_) {
            // rm-inkd may itself own EVIOCGRAB while Pen Refresh is enabled.
            // Stop it first so sleepd can become the one unambiguous owner of
            // the physical stream for the complete non-interactive interval.
            if (!systemctl("stop", {"rm-inkd.service"})) return false;
            marker_inkd_stopped_ = true;
        }
        if (marker_guard_.acquire()) return true;

        const int grab_error = errno;
        std::cerr << "sleepd: cannot suppress standby marker input: "
                  << std::strerror(grab_error) << '\n';
        if (systemctl("reset-failed", {"rm-inkd.service"}) &&
            systemctl("start", {"rm-inkd.service"}))
            marker_inkd_stopped_ = false;
        errno = grab_error;
        return false;
    }

    bool restore_inkd_only() {
        if (!marker_inkd_stopped_) return true;
        if (!systemctl("reset-failed", {"rm-inkd.service"}) ||
            !systemctl("start", {"rm-inkd.service"}))
            return false;
        marker_inkd_stopped_ = false;
        return true;
    }

    bool quiesce_bridges() {
        if (!marker_guard_.held() || !marker_inkd_stopped_) {
            errno = EBUSY;
            return false;
        }
        move_standby_blocker_logged_ = false;
        if (!request_standby("show")) return false;
        {
            // From this point onward the panel may contain the standby frame,
            // even if a screen-on edge aborts before systemctl stop. Remember
            // that a full display restore is owed independently of whether
            // both unit stops ultimately succeed.
            std::lock_guard lock(state_.mutex);
            state_.display_restore_needed = true;
        }
        if (!wait_for_standby_ack()) {
            // Wake/eligibility changes supersede the show request. Replace it
            // immediately so displayd can abort its settle dwell instead of
            // completing an obsolete standby frame before the worker's next
            // pass notices the wake.
            static_cast<void>(request_standby("clear"));
            return false;
        }
        if (!standby_paint_still_valid()) return false;
        if (!systemctl("stop", {"rm-android-displayd.service"}))
            return false;
        {
            std::lock_guard lock(state_.mutex);
            state_.bridges_quiesced = true;
        }
        return true;
    }

    void signal_full_refresh() const {
        const auto pid_text = read_line(options_.display_pid);
        if (!pid_text) return;
        std::uint64_t pid{};
        const auto [end, error] =
            std::from_chars(pid_text->data(), pid_text->data() + pid_text->size(), pid, 10);
        if (error == std::errc{} && end == pid_text->data() + pid_text->size() &&
            pid > 1 && pid <= static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max()))
            static_cast<void>(::kill(static_cast<pid_t>(pid), SIGUSR1));
    }

    bool restore_bridges() {
        restore_runtime_wakesources();
        if (!request_standby("clear") || !release_move_standby_base())
            return false;
        // Deliberate screen-off/on cycles are successful unit starts too, so
        // they consume systemd's start-rate budget. Reset it before every
        // attended wake; otherwise the fourth quick sleep can trigger the
        // display unit's StartLimitAction=reboot fallback.
        if (!systemctl("reset-failed", {"rm-android-displayd.service", "rm-inkd.service"}))
            return false;
        if (!systemctl("start", {"rm-android-displayd.service", "rm-inkd.service"}))
            return false;
        marker_inkd_stopped_ = false;
        {
            std::lock_guard lock(state_.mutex);
            state_.bridges_quiesced = false;
            state_.display_restore_needed = false;
        }
        signal_full_refresh();
        return true;
    }

    void wake_guest_for_hall() {
        bool pending{};
        {
            std::lock_guard lock(state_.mutex);
            pending = state_.hall_wake_pending;
            state_.hall_wake_pending = false;
        }
        if (pending && read_line(options_.session_state).value_or("") == "android")
            static_cast<void>(run_command({options_.runc, "exec", options_.container,
                                           "/system/bin/input", "keyevent", "224"}));
    }

    std::string last_wake_reason() {
        std::lock_guard lock(state_.mutex);
        return state_.last_wake_reason;
    }

    bool background_rtc_active() {
        std::lock_guard lock(state_.mutex);
        return state_.background_rtc_resume;
    }

    struct HallStatus {
        bool connected{};
        std::optional<bool> lid_closed;
        std::optional<bool> pen_inserted;
    };

    HallStatus hall_status() {
        std::lock_guard lock(state_.mutex);
        return {state_.hall_connected, state_.lid_closed, state_.pen_inserted};
    }

    void publish_status(std::string_view phase, std::string_view detail,
                        const PanelState& panel) {
        const auto current = inputs(panel);
        const auto hall = hall_status();
        const bool network_sleeping = network_manager_sleeping();
        const bool network_lock_bridged = network_manager_wake_lock_bridged();
        const auto usb_online = read_unsigned(options_.usb_online);
        const auto wake_locks = active_wake_locks();
        std::ostringstream output;
        output << "{\"schema\":1,\"phase\":\"" << json_escape(phase)
               << "\",\"detail\":\"" << json_escape(detail)
               << "\",\"sessionAndroid\":" << (current.session_android ? "true" : "false")
               << ",\"screen\":\""
               << (!current.screen_known ? "unknown" : current.screen_off ? "off" : "on")
               << "\",\"screenHeartbeatFresh\":"
               << (current.screen_heartbeat_fresh ? "true" : "false")
               << ",\"guestBlockers\":";
        if (current.guest_known) output << current.guest_blockers;
        else output << "null";
        output << ",\"heartbeatFresh\":" << (current.heartbeat_fresh ? "true" : "false")
               << ",\"deepSleepEnabled\":"
               << (current.deep_sleep_enabled ? "true" : "false")
               << ",\"suspendEventsReady\":"
               << (current.suspend_events_ready ? "true" : "false")
               << ",\"wakeLockHeld\":" << (wake_lock_held_.load() ? "true" : "false")
               << ",\"networkManagerSleeping\":"
               << (network_sleeping ? "true" : "false")
               << ",\"networkManagerWakeLockBridged\":"
               << (network_lock_bridged ? "true" : "false")
               << ",\"networkManagerWakeLockReleases\":"
               << network_manager_wake_lock_releases_.load()
               << ",\"keepWifiAwakeDuringSleep\":"
               << (keep_wifi_awake_during_sleep() ? "true" : "false")
               << ",\"guestWifiSleepPrepared\":"
               << (guest_wifi_sleep_prepared_.load() ? "true" : "false")
               << ",\"guestWifiRestorePending\":"
               << (wifi_restore_pending() ? "true" : "false")
               << ",\"backgroundRtcActive\":"
               << (background_rtc_active() ? "true" : "false")
               << ",\"backgroundRtcRetained\":" << background_rtc_retained_.load()
               << ",\"resumeProbeGeneration\":" << resume_probe_generation_.load()
               << ",\"resumeProbeWrites\":" << resume_probe_writes_.load()
               << ",\"usbOnline\":";
        if (usb_online) output << (*usb_online != 0 ? "true" : "false");
        else output << "null";
        output << ",\"staleChargerRepairs\":" << stale_charger_repairs_.load();
        auto write_lock_array = [&](const std::vector<std::string>& locks,
                                    bool unexpected_only) {
            output << '[';
            bool first = true;
            for (const auto& lock : locks) {
                const bool expected =
                    (lock == options_.wake_lock_name && wake_lock_held_.load()) ||
                    (lock == options_.network_manager_wake_lock_name && !network_sleeping) ||
                    (lock == "udev.charger" && usb_online && *usb_online != 0);
                if (unexpected_only && expected) continue;
                if (!first) output << ',';
                first = false;
                output << '\"' << json_escape(lock) << '\"';
            }
            output << ']';
        };
        output << ",\"activeWakeLocks\":";
        if (wake_locks) write_lock_array(*wake_locks, false);
        else output << "null";
        output << ",\"unexpectedWakeLocks\":";
        if (wake_locks) write_lock_array(*wake_locks, true);
        else output << "null";
        output
               << ",\"bridgesQuiesced\":"
               << (current.bridges_quiesced ? "true" : "false")
               << ",\"displayRestoreNeeded\":"
               << (display_restore_needed() ? "true" : "false")
               << ",\"markerInputSuppressed\":"
               << (marker_guard_.held() ? "true" : "false")
               << ",\"inkdStoppedForScreenOff\":"
               << (marker_inkd_stopped_ ? "true" : "false")
               << ",\"hallConnected\":" << (hall.connected ? "true" : "false")
               << ",\"folio\":\""
               << (!hall.lid_closed ? "unknown" : *hall.lid_closed ? "closed" : "open")
               << "\",\"penHolder\":\""
               << (!hall.pen_inserted ? "unknown"
                                      : *hall.pen_inserted ? "inserted" : "removed")
               << "\""
               << ",\"panelReady\":" << (panel.known && panel.ready ? "true" : "false")
               << ",\"vpddTimeoutMs\":";
        if (panel.known) output << panel.vpdd_timeout_ms;
        else output << "null";
        output << ",\"panelWakeActiveMs\":";
        if (panel.known) output << panel.active_time_ms;
        else output << "null";
        output << ",\"lastWakeReason\":\"" << json_escape(last_wake_reason()) << "\"}\n";
        static_cast<void>(write_text_atomic(options_.status_file, output.str()));
    }

    void worker_loop() {
        std::optional<Clock::time_point> panel_wait_started;
        PanelState panel;
        while (!stopped()) {
            wake_guest_for_hall();
            auto current = inputs(panel);
            if (current.session_android && current.screen_known && current.screen_off &&
                (!marker_guard_.held() || !marker_inkd_stopped_)) {
                // Pen isolation is a screen-off invariant, not a suspend
                // eligibility condition. Keep it in force even when VBUS, an
                // Android blocker, or an explicit maintenance inhibit keeps
                // the CPU and display bridge awake.
                static_cast<void>(hold_wake_lock());
                publish_status("preparing", "suppressing-marker-input", panel);
                if (!suppress_marker_input()) {
                    publish_status("error", "marker-input-suppression-failed", panel);
                    wait_for_change(500ms);
                    continue;
                }
                current = inputs(panel);
            }
            if (current.session_android && current.screen_known && current.screen_off &&
                !guest_wifi_sleep_prepared_.load()) {
                // Apply this at the accepted screen-off edge, before painting
                // standby. That guarantees the battery policy still applies
                // when USB, a guest blocker, or the deep-sleep opt-out keeps
                // the CPU awake, and any Wi-Fi status-icon redraw precedes the
                // final standby frame rather than invalidating it afterward.
                static_cast<void>(hold_wake_lock());
                publish_status("preparing", "applying-guest-wifi-sleep-policy", panel);
                if (!prepare_guest_wifi_for_standby()) {
                    publish_status("error", "guest-wifi-sleep-policy-failed", panel);
                    wait_for_change(1s);
                    continue;
                }
                guest_wifi_sleep_prepared_.store(true);
                current = inputs(panel);
            }
            auto assessment = rm::android::sleep::assess(current);

            if (!assessment.may_quiesce) {
                static_cast<void>(hold_wake_lock());
                const bool retain_network_sleep = retain_background_rtc_sleep();
                if (!retain_network_sleep) {
                    if (!ensure_network_manager_awake())
                        std::cerr << "sleepd: failed to wake NetworkManager after suspend abort\n";
                    restore_runtime_wakesources();
                }
                panel_wait_started.reset();
                if (!current.session_android) {
                    // sessiond owns both panel stacks during a UI transition.
                    // Forget every guest-derived lease and our old stop result
                    // so an Android return can never unlock against bridges
                    // sessiond has since started.
                    {
                        std::lock_guard lock(state_.mutex);
                        state_.bridges_quiesced = false;
                        state_.display_restore_needed = false;
                        state_.screen_off.reset();
                        state_.blockers.reset();
                        state_.background_rtc_resume = false;
                    }
                    marker_guard_.force_release();
                    marker_inkd_stopped_ = false;
                    guest_wifi_sleep_prepared_.store(false);
                    panel = {};
                    finish_wake_record("session-exit");
                }
                if (display_restore_needed() && current.session_android &&
                    current.screen_known && !current.screen_off) {
                    publish_status("resuming-display", "screen-on", panel);
                    if (!restore_bridges()) {
                        publish_status("error", "display-restart-failed", panel);
                        wait_for_change(1s);
                        continue;
                    }
                    panel = {};
                }
                if (current.session_android && current.screen_known &&
                    !current.screen_off) {
                    if (!restore_inkd_only()) {
                        publish_status("error", "ink-restart-failed", panel);
                        wait_for_change(1s);
                        continue;
                    }
                    const auto release = marker_guard_.release_if_idle();
                    if (release == StandbyMarkerGuard::ReleaseResult::error) {
                        publish_status("error", "marker-input-release-failed", panel);
                        wait_for_change(500ms);
                        continue;
                    }
                    if (guest_wifi_sleep_prepared_.load() || wifi_restore_pending()) {
                        publish_status("resuming-network", "restoring-guest-wifi", panel);
                        if (!restore_guest_wifi_after_wake()) {
                            // The display is already live. Keep the persistent
                            // marker and retry without trapping the user behind
                            // a stale standby frame.
                            publish_status("error", "guest-wifi-restore-failed", panel);
                            wait_for_change(1s);
                            continue;
                        }
                        guest_wifi_sleep_prepared_.store(false);
                    }
                }
                publish_status("awake", rm::android::sleep::block_reason_name(assessment.reason),
                               panel);
                wait_for_change(500ms);
                continue;
            }

            if (!current.bridges_quiesced) {
                static_cast<void>(hold_wake_lock());
                panel = {};
                // A prior attempt may have painted standby and then aborted or
                // only partly stopped the unit set. Normalize both bridges and
                // repaint before beginning another ordered quiesce attempt.
                if (display_restore_needed()) {
                    publish_status("recovering-display", "incomplete-quiesce", panel);
                    if (!restore_bridges()) {
                        publish_status("error", "display-recovery-failed", panel);
                        wait_for_change(1s);
                    }
                    continue;
                }
                publish_status("preparing", "painting-standby", panel);
                if (!quiesce_bridges()) {
                    publish_status("error", "panel-quiesce-failed", panel_state());
                    // A wake edge is expected cancellation, not a failed
                    // panel operation. Loop immediately so restore_bridges()
                    // can repaint without a one-second artificial pause.
                    if (can_quiesce()) wait_for_change(1s);
                    continue;
                }
                panel_wait_started = Clock::now();
                continue;
            }

            // Sampling cumulative active_time_ms needs two reads 25 ms apart.
            // Do that only while waiting for the stopped panel to settle; a
            // screen-on device must not pay a permanent polling tax. The final
            // unlock independently re-samples, so a cached ready state cannot
            // make kernel suspend unsafe.
            if (!panel.known || !panel.ready) {
                panel = panel_state();
                current = inputs(panel);
                assessment = rm::android::sleep::assess(current);
                if (!assessment.may_quiesce) continue;
            }

            if (!panel.known || !panel.ready) {
                static_cast<void>(hold_wake_lock());
                if (!panel_wait_started) panel_wait_started = Clock::now();
                const bool expired =
                    Clock::now() - *panel_wait_started > options_.panel_timeout;
                publish_status(expired ? "error" : "panel-powerdown",
                               !panel.known ? "panel-state-unavailable"
                                            : expired ? "panel-powerdown-timeout"
                                                      : "waiting-for-g2194",
                               panel);
                wait_for_change(100ms);
                continue;
            }

            if (!current.deep_sleep_enabled) {
                static_cast<void>(hold_wake_lock());
                static_cast<void>(ensure_network_manager_awake());
                restore_runtime_wakesources();
                publish_status("standby-awake", "deep-sleep-disabled", panel);
                wait_for_change(1s);
                continue;
            }
            if (!current.suspend_events_ready) {
                static_cast<void>(hold_wake_lock());
                static_cast<void>(ensure_network_manager_awake());
                publish_status("standby-awake", "suspend-events-unavailable", panel);
                wait_for_change(1s);
                continue;
            }
            bool in_resume_grace{};
            {
                std::lock_guard lock(state_.mutex);
                in_resume_grace = Clock::now() < state_.resume_not_before;
            }
            if (in_resume_grace) {
                static_cast<void>(hold_wake_lock());
                if (!retain_background_rtc_sleep())
                    static_cast<void>(ensure_network_manager_awake());
                publish_status("resume-grace", "waiting-for-guest", panel);
                wait_for_change(100ms);
                continue;
            }

            // Avoid repeatedly switching wake-source policy while a cable is
            // knowingly holding udev.charger. Re-read at the final boundary
            // below as well, so an attach racing this check still fails safe.
            const auto usb_online = read_unsigned(options_.usb_online);
            if (!usb_online || *usb_online != 0) {
                static_cast<void>(hold_wake_lock());
                static_cast<void>(ensure_network_manager_awake());
                restore_runtime_wakesources();
                if (usb_online && *usb_online != 0) finish_wake_record("usb-attached");
                publish_status(usb_online ? "standby-awake" : "error",
                               usb_online ? "usb-connected"
                                          : "usb-state-unavailable",
                               panel);
                wait_for_change(1s);
                continue;
            }

            bool configured{};
            {
                std::lock_guard lock(state_.mutex);
                configured = state_.sleep_wakesources;
            }
            if (!configured) {
                static_cast<void>(hold_wake_lock());
                publish_status("preparing", "configuring-wake-sources", panel);
                if (!configure_wakesources(options_.sleep_wakesrc,
                                           kRequiredSleepWakeSources)) {
                    static_cast<void>(configure_wakesources(options_.runtime_wakesrc));
                    publish_status("error", "wake-source-configuration-failed", panel);
                    wait_for_change(1s);
                    continue;
                }
                {
                    std::lock_guard lock(state_.mutex);
                    state_.sleep_wakesources = true;
                }
                // Match stock's suspend preparation. Missing charger sysfs is
                // tolerated on simulator builds; wake-source setup is not.
                // Restore the exact prior mode after resume or an aborted
                // final eligibility check.
                prepare_charger_mode();
                ::sync();
            }

            const auto network_sleep = prepare_network_manager_sleep();
            if (network_sleep != NetworkManagerSleepResult::ready) {
                static_cast<void>(hold_wake_lock());
                static_cast<void>(ensure_network_manager_awake());
                restore_runtime_wakesources();
                publish_status(network_sleep == NetworkManagerSleepResult::usb_connected
                                   ? "standby-awake"
                                   : "error",
                               network_sleep == NetworkManagerSleepResult::usb_connected
                                   ? "usb-connected"
                                   : "network-manager-sleep-failed",
                               panel);
                wait_for_change(1s);
                continue;
            }

            const auto charger_lock = reconcile_charger_wake_lock();
            if (charger_lock != ChargerLockResult::ready) {
                static_cast<void>(hold_wake_lock());
                static_cast<void>(ensure_network_manager_awake());
                restore_runtime_wakesources();
                publish_status(charger_lock == ChargerLockResult::usb_connected
                                   ? "standby-awake"
                                   : "error",
                               charger_lock == ChargerLockResult::usb_connected
                                   ? "usb-connected"
                                   : "charger-wake-lock-repair-failed",
                               panel);
                wait_for_change(1s);
                continue;
            }

            // Snapshot only wake-capable timerfds (clock IDs 8/9) immediately
            // before the final unlock. This records process comm + UID and a
            // relative deadline only: no package, account, document or payload
            // data ever leaves /proc or enters telemetry.
            {
                auto timers = snapshot_armed_wake_timers();
                std::lock_guard lock(telemetry_mutex_);
                armed_timers_before_suspend_ = std::move(timers);
            }

            PanelState final_panel;
            const auto unlock = release_if_still_eligible(final_panel);
            if (unlock == UnlockResult::ineligible) {
                if (!retain_background_rtc_sleep()) {
                    static_cast<void>(ensure_network_manager_awake());
                    restore_runtime_wakesources();
                }
                continue;
            }
            if (unlock == UnlockResult::error) {
                static_cast<void>(ensure_network_manager_awake());
                restore_runtime_wakesources();
                publish_status("error", "wake-lock-release-failed", final_panel);
                wait_for_change(1s);
                continue;
            }
            finish_wake_record("resuspended");
            publish_status("sleep-ready", "autosleep-unlocked", final_panel);
            wait_for_change(1s);
        }
    }

    void receive_prepare_message() {
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            const int client = ::accept4(prepare_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (client < 0) return;
            rm::android::LocalPeerIdentity identity;
            pollfd pending{client, POLLIN, 0};
            std::array<char, 64> payload{};
            const bool trusted = rm::android::read_local_peer_identity(client, identity) &&
                rm::android::authorize_local_uid(identity, options_.guest_uid);
            const auto count = trusted && ::poll(&pending, 1, 100) > 0
                ? ::recv(client, payload.data(), payload.size(), MSG_DONTWAIT | MSG_TRUNC) : -1;
            const auto parsed = count > 0 && static_cast<std::size_t>(count) <= payload.size()
                ? rm::android::sleep::parse_message(std::string_view(payload.data(), count))
                : std::nullopt;
            if (parsed && parsed->kind == rm::android::sleep::MessageKind::prepare) {
                // A connected reply crosses the Android network namespace;
                // an abstract datagram return address cannot do that.
                // Preparation is only an image latch, never a suspend lease.
                bool accepted = false;
                if (parsed->screen_off) {
                    accepted = write_text_atomic(options_.standby_freeze, "frozen\n");
                } else {
                    std::error_code failure;
                    std::filesystem::remove(options_.standby_freeze, failure);
                    accepted = !failure;
                }
                const std::string_view reply = parsed->screen_off ? "frozen" : "released";
                if (accepted && ::send(client, reply.data(), reply.size(),
                        MSG_DONTWAIT | MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size())) {
                    std::cerr << "sleepd: Move pre-transition standby base " << reply << '\n';
                } else {
                    std::cerr << "sleepd: Move standby preparation acknowledgement failed\n";
                }
            }
            ::close(client);
        }
    }

    void receive_control_message() {
        std::array<char, 256> payload{};
        std::array<char, CMSG_SPACE(sizeof(ucred))> control{};
        iovec vector{payload.data(), payload.size()};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        const auto count = ::recvmsg(control_fd_, &message, MSG_DONTWAIT);
        if (count <= 0) return;
        const ucred* credentials = nullptr;
        for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
             header = CMSG_NXTHDR(&message, header)) {
            if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
                header->cmsg_len >= CMSG_LEN(sizeof(ucred))) {
                credentials = reinterpret_cast<const ucred*>(CMSG_DATA(header));
                break;
            }
        }
        if (credentials == nullptr)
            return;
        rm::android::LocalPeerIdentity identity;
        identity.pid = credentials->pid;
        identity.uid = credentials->uid;
        identity.primary_gid = credentials->gid;
        identity.same_pid_namespace =
            rm::android::peer_pid_is_in_current_pid_namespace(credentials->pid);
        if (!rm::android::authorize_local_uid(identity, options_.guest_uid))
            return;
        const auto parsed = rm::android::sleep::parse_message(
            std::string_view(payload.data(), static_cast<std::size_t>(count)));
        if (!parsed) return;
        if (parsed->kind == rm::android::sleep::MessageKind::prepare) return;
        if (parsed->kind == rm::android::sleep::MessageKind::wake) {
            apply_wake_edge(false);
            return;
        }
        const bool must_hold =
            (parsed->kind == rm::android::sleep::MessageKind::blockers &&
             parsed->blockers != 0) ||
            (parsed->kind == rm::android::sleep::MessageKind::screen &&
             !parsed->screen_off);
        bool cancel_standby = false;
        {
            // Lock ordering is always wake -> state when both are needed; the
            // final unlock path uses the same order.
            std::lock_guard wake_lock(wake_mutex_);
            if (must_hold && !hold_wake_lock_locked())
                std::cerr << "sleepd: synchronous wake-lock acquire failed\n";
            std::lock_guard state_lock(state_.mutex);
            if (parsed->kind == rm::android::sleep::MessageKind::blockers) {
                state_.blockers = parsed->blockers;
                state_.last_blocker_message = Clock::now();
            } else {
                state_.screen_off = parsed->screen_off;
                state_.last_screen_message = Clock::now();
                if (!parsed->screen_off) state_.background_rtc_resume = false;
                cancel_standby = !parsed->screen_off && state_.display_restore_needed;
            }
            state_.changed.notify_all();
        }
        note_lease_reply(parsed->kind,
                         parsed->kind == rm::android::sleep::MessageKind::blockers
                             ? std::optional<std::uint32_t>(parsed->blockers)
                             : std::nullopt,
                         parsed->screen_off);
        if (parsed->kind == rm::android::sleep::MessageKind::screen && !parsed->screen_off)
            finish_wake_record("interactive-screen");
        if (cancel_standby) static_cast<void>(request_standby("clear"));
    }

    void handle_suspend_signal(int signal) {
        if (signal == SIGRTMAX) {
            // Reacquire and invalidate the pre-suspend leases as one critical
            // section. release_if_still_eligible() takes these locks in the
            // same order, so it can never unlock between the two operations.
            const auto reason = read_line(options_.wake_reason).value_or("unknown");
            std::string lower = reason;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            const bool retain_network_sleep = background_rtc_candidate(lower);
            {
                std::lock_guard wake_lock(wake_mutex_);
                if (!hold_wake_lock_locked())
                    std::cerr << "sleepd: cannot reacquire wake lock after resume\n";
                std::lock_guard state_lock(state_.mutex);
                // A pre-suspend zero is stale after resume. Wait for the
                // SystemSuspend heartbeat and a fresh screen-state lease.
                state_.blockers.reset();
                state_.screen_off.reset();
                state_.resume_not_before = Clock::now() + options_.resume_grace;
                state_.last_wake_reason = reason;
                state_.background_rtc_resume = retain_network_sleep;
                state_.changed.notify_all();
            }
            const auto probe_generation = publish_resume_probe();
            begin_wake_record(reason, rtc_alarm_reason(lower), retain_network_sleep,
                              probe_generation);
            if (retain_network_sleep) {
                background_rtc_retained_.fetch_add(1);
                std::cerr << "sleepd: retained NetworkManager sleep for background RTC wake\n";
            } else if (!ensure_network_manager_awake()) {
                std::cerr << "sleepd: cannot wake NetworkManager after resume\n";
            }
            const bool hall_reason = lower.find("gpio-hall") != std::string::npos ||
                                     lower.find("hall-sensor") != std::string::npos;
            if (hall_reason) {
                // Both physical switches share one kernel wake-source name.
                // Compare their actual states with the pre-suspend baseline:
                // folio-open and pen-removal wake Android; folio-close and
                // pen-insertion do not. Fall back to the old generic wake only
                // if the evdev state cannot be compared safely.
                const bool had_baseline = hall_switches_.complete();
                const bool opened = open_hall_device(true, !had_baseline);
                const bool drained = opened && discard_pending_hall_events();
                const auto sample = drained ? sample_hall_switches(true) : HallSampleResult{};
                if (!had_baseline || !sample.sampled || !sample.comparable)
                    apply_wake_edge(true);
            }
            return;
        }
        if (signal == SIGRTMAX - 2) {
            // The kernel grants only ~100 ms here. All expensive work was
            // completed before unlocking; this is solely a final fail-closed
            // validation against a last-moment state change.
            const auto panel = panel_state();
            bool grace_elapsed{};
            {
                std::lock_guard lock(state_.mutex);
                grace_elapsed = Clock::now() >= state_.resume_not_before;
            }
            if (!grace_elapsed || !rm::android::sleep::assess(inputs(panel)).may_suspend)
                static_cast<void>(hold_wake_lock());
        }
        // SIGRTMAX-1 (PM_SUSPEND_PREPARE) is intentionally informational.
    }

    void event_loop() {
        while (true) {
            static_cast<void>(open_hall_device());
            pollfd descriptors[4]{{control_fd_, POLLIN, 0},
                                  {signal_fd_, POLLIN, 0},
                                  {hall_fd_, POLLIN, 0},
                                  {prepare_fd_, POLLIN, 0}};
            const int ready = ::poll(descriptors, 4, 500);
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if ((descriptors[3].revents & POLLIN) != 0) receive_prepare_message();
            if ((descriptors[0].revents & POLLIN) != 0) {
                while (true) {
                    pollfd pending{control_fd_, POLLIN, 0};
                    if (::poll(&pending, 1, 0) <= 0 || (pending.revents & POLLIN) == 0) break;
                    receive_control_message();
                }
            }
            if ((descriptors[1].revents & POLLIN) != 0) {
                signalfd_siginfo info{};
                while (::read(signal_fd_, &info, sizeof(info)) ==
                       static_cast<ssize_t>(sizeof(info))) {
                    if (info.ssi_signo == SIGINT || info.ssi_signo == SIGTERM) {
                        stop_fail_closed();
                        return;
                    }
                    handle_suspend_signal(static_cast<int>(info.ssi_signo));
                }
            }
            if (hall_fd_ >= 0 && (descriptors[2].revents & POLLIN) != 0)
                receive_hall_events();
            if (hall_fd_ >= 0 &&
                (descriptors[2].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                close_hall_device();
            if ((descriptors[0].revents & (POLLERR | POLLNVAL)) != 0 ||
                (descriptors[1].revents & (POLLERR | POLLNVAL)) != 0)
                break;
        }
        stop_fail_closed();
    }
};

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::cerr << "usage: rm-android-sleepd [--socket PATH] [--socket-gid GID]"
                     " [--guest-uid UID] [--wake-lock PATH] [--wake-unlock PATH]"
                     " [--active-wake-locks PATH]"
                     " [--session-state PATH] [--enable-file PATH] [--disable-file PATH] [--inhibit-file PATH]"
                     " [--standby-request PATH] [--standby-freeze PATH]"
                     " [--status-file PATH]"
                     " [--wake-history-file PATH] [--resume-probe-file PATH]"
                     " [--wifi-owner-file PATH] [--display-tuning-file PATH]"
                     " [--eink-tuning-preferences PATH]"
                     " [--wifi-sleep-restore-marker PATH] [--proc-root PATH]"
                     " [--vpdd-timeout PATH] [--wakeup-root PATH]"
                     " [--panel-wakeup-name NAME]"
                     " [--suspend-event PATH] [--wake-reason PATH]"
                     " [--wakesrc PATH] [--sleep-wakesrc PATH]"
                     " [--runtime-wakesrc PATH] [--charger-mode PATH]"
                     " [--usb-online PATH] [--systemctl PATH] [--busctl PATH]"
                     " [--network-manager-unit UNIT]"
                     " [--network-manager-wake-lock-name NAME]"
                     " [--hall-device PATH] [--marker-device PATH|none]"
                     " [--heartbeat-timeout-ms N] [--screen-heartbeat-timeout-ms N]"
                     " [--standby-timeout-ms N] [--panel-timeout-ms N]"
                     " [--resume-grace-ms N] [--power-wake-grace-ms N]"
                     " [--command-timeout-ms N] [--wifi-transition-timeout-ms N]\n";
        return 2;
    }
    return Coordinator(std::move(options)).run();
}
