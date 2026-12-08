// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/session_logic.hpp"
#include "rm_android/guest_session_notice.hpp"
#include "rm_android/xovi_session.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <linux/input.h>
#include <linux/uinput.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

// Android/Xochitl session broker (docs/SESSION_SWITCH.md). Owns the only
// legal path between "the container stack has the panel" and "stock xochitl
// has the panel": both directions are ordered step lists decided by the pure
// state machine in session_logic, executed here with verification, and every
// failure converges to a running session. The daemon never reboots, never
// powers off and never touches slot state; the untouched stock slot stays the
// manual escape (the installer's "Boot stock" or `rm-slotctl select`, see
// docs/DUAL_BOOT.md). A plain reboot returns to the selected Android slot.
//
// Interfaces:
//   /run/rm-session/request         "stock" | "android", consumed by unlink
//   /run/rm-session/state           state name + optional detail line
//   /run/rm-session/xochitl-allowed xochitl's ConditionPathExists grant
//   power key (stock session only)  short replayed to xochitl, long = return

namespace session = rm::android::session;

namespace {

std::sig_atomic_t volatile running = 1;
void stop_signal(int) { running = 0; }

constexpr char wake_lock_name[] = "rm-session-switch";

struct Options {
    std::string request_file{"/run/rm-session/request"};
    std::string state_file{"/run/rm-session/state"};
    std::string flag_file{"/run/rm-session/xochitl-allowed"};
    std::string power_device{"/dev/input/event0"};
    std::string runc{"/usr/bin/runc"};
    std::string container{"rm-android"};
    // Owns the host swap policy of the Android session (session-swap).
    std::string runtime_prepare{"/usr/lib/remarkable-android/runtime-prepare"};
    std::string phy{"mwiphy0"};
    std::string backlight{"/sys/class/backlight/rm_frontlight"};
    std::string usb_control_socket{"/run/remarkable-android-guest/usb-control.sock"};
    std::string usb_restore_marker{"/run/remarkable-android/usb-restore-mtp"};
    // Owner XOVI extensions remain opt-in. The small bundled XOVI runtime is
    // not: it injects the last-item Android return entry that prevents a user
    // becoming stranded in this same-slot stock session when AppLoad is not
    // installed. Upstream start/stock scripts are never called because they
    // mount over the safety gate and restart xochitl independently.
    std::string xovi_preference{
        "/home/root/.local/share/remarkable-android/xovi-session-enabled"};
    std::string xovi_library{"/home/root/xovi/xovi.so"};
    std::string xovi_service_root{"/home/root/xovi/services/xochitl.service"};
    std::string bundled_xovi_library{
        "/usr/lib/remarkable-android/stock-menu/xovi.so"};
    std::string bundled_xovi_service_root{
        "/usr/lib/remarkable-android/stock-menu/services/xochitl.service"};
    std::string bundled_xovi_bridge{
        "/usr/lib/remarkable-android/stock-menu/extensions.d/"
        "rm-android-session-bridge.so"};
    std::string bundled_xovi_menu_patch{
        "/usr/lib/remarkable-android/stock-menu/exthome/qt-resource-rebuilder/"
        "remarkable-android-menu.qmd"};
    std::string xovi_dropin{
        "/run/systemd/system/xochitl.service.d/50-rm-session-xovi.conf"};
    std::string xovi_guard{
        "/etc/systemd/system/xochitl.service.d/zz-rm-session.conf"};
    std::string xovi_overlay_cleanup_unit{"rm-xovi-overlay-cleanup.service"};
    // AppLoad scans this shared-home directory once while XOVI constructs.
    // Sessiond exposes one runtime-backed external app there before xochitl
    // starts, then removes it after xochitl exits. The indirection through
    // /run makes a crash/reboot leave only a harmless broken link on a real
    // stock-slot boot, never a launcher that can write to the wrong host.
    std::string xovi_appload_directory{"/home/root/xovi/exthome/appload"};
    std::string xovi_appload_launcher{
        "/usr/lib/remarkable-android/appload/switch-to-android"};
    std::string freezer_root{"/sys/fs/cgroup/freezer"};
    // Where runc places the container on a host whose systemd only supports
    // the unified cgroup v2 hierarchy (stock 3.29 onward): a child of the
    // container service's delegated cgroup, as rendered into the OCI config
    // by oci-device-policy. There is no freezer controller on that hierarchy;
    // the cgroup itself carries cgroup.freeze and reports in cgroup.events.
    std::string unified_container_cgroup{
        "/sys/fs/cgroup/system.slice/rm-android-container.service/rm-android"};
    std::string host_ip{"/usr/lib/remarkable-android/bin/ip"};
    // A freeze longer than this returns cold instead of thawing. Android's
    // watchdogs and alarms measure CLOCK_MONOTONIC, which keeps running under
    // the freezer, so a very long freeze thaws into a large apparent stall.
    // Long excursions therefore pay a boot rather than risk a framework
    // restart storm.
    unsigned warm_max_freeze_s{1800};
    std::string inhibit_dir{"/run/remarkable-android"};
    std::string runtime_stage_unit{"rm-android-runtime-stage.service"};
    std::string splash{"/usr/sbin/rm-session-splash"};
    std::string waveform_dir{"/usr/share/remarkable"};
    unsigned long_press_ms{600};
    unsigned double_tap_ms{600};
    unsigned cooldown_s{20};
    unsigned reconcile_grace_s{10};
    unsigned stop_timeout_s{60};
    unsigned xochitl_timeout_s{70};
    unsigned boot_timeout_s{120};
    unsigned splash_timeout_ms{3000};
    bool no_grab{false};
};

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto value = [&](std::string& target) {
            if (++i >= argc) return false;
            target = argv[i];
            return true;
        };
        auto number = [&](unsigned& target, unsigned long maximum) {
            if (++i >= argc) return false;
            char* end{};
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0' || parsed == 0 || parsed > maximum)
                return false;
            target = static_cast<unsigned>(parsed);
            return true;
        };
        if (argument == "--request-file") { if (!value(options.request_file)) return false; }
        else if (argument == "--state-file") { if (!value(options.state_file)) return false; }
        else if (argument == "--flag-file") { if (!value(options.flag_file)) return false; }
        else if (argument == "--power") { if (!value(options.power_device)) return false; }
        else if (argument == "--runc") { if (!value(options.runc)) return false; }
        else if (argument == "--container") { if (!value(options.container)) return false; }
        else if (argument == "--runtime-prepare") {
            if (!value(options.runtime_prepare)) return false;
        }
        else if (argument == "--phy") { if (!value(options.phy)) return false; }
        else if (argument == "--backlight") { if (!value(options.backlight)) return false; }
        else if (argument == "--usb-control-socket") {
            if (!value(options.usb_control_socket)) return false;
        }
        else if (argument == "--usb-restore-marker") {
            if (!value(options.usb_restore_marker)) return false;
        }
        else if (argument == "--xovi-preference") { if (!value(options.xovi_preference)) return false; }
        else if (argument == "--xovi-library") { if (!value(options.xovi_library)) return false; }
        else if (argument == "--xovi-service-root") { if (!value(options.xovi_service_root)) return false; }
        else if (argument == "--bundled-xovi-library") {
            if (!value(options.bundled_xovi_library)) return false;
        }
        else if (argument == "--bundled-xovi-service-root") {
            if (!value(options.bundled_xovi_service_root)) return false;
        }
        else if (argument == "--bundled-xovi-bridge") {
            if (!value(options.bundled_xovi_bridge)) return false;
        }
        else if (argument == "--bundled-xovi-menu-patch") {
            if (!value(options.bundled_xovi_menu_patch)) return false;
        }
        else if (argument == "--xovi-dropin") { if (!value(options.xovi_dropin)) return false; }
        else if (argument == "--xovi-guard") { if (!value(options.xovi_guard)) return false; }
        else if (argument == "--xovi-overlay-cleanup-unit") {
            if (!value(options.xovi_overlay_cleanup_unit)) return false;
        }
        else if (argument == "--xovi-appload-directory") {
            if (!value(options.xovi_appload_directory)) return false;
        }
        else if (argument == "--xovi-appload-launcher") {
            if (!value(options.xovi_appload_launcher)) return false;
        }
        else if (argument == "--freezer-root") { if (!value(options.freezer_root)) return false; }
        else if (argument == "--unified-container-cgroup") { if (!value(options.unified_container_cgroup)) return false; }
        else if (argument == "--host-ip") { if (!value(options.host_ip)) return false; }
        else if (argument == "--warm-max-freeze-s") { if (!number(options.warm_max_freeze_s, 86400)) return false; }
        else if (argument == "--runtime-stage-unit") { if (!value(options.runtime_stage_unit)) return false; }
        else if (argument == "--splash") { if (!value(options.splash)) return false; }
        else if (argument == "--waveform-dir") { if (!value(options.waveform_dir)) return false; }
        else if (argument == "--long-press-ms") { if (!number(options.long_press_ms, 5000)) return false; }
        else if (argument == "--double-tap-ms") { if (!number(options.double_tap_ms, 5000)) return false; }
        else if (argument == "--cooldown-s") { if (!number(options.cooldown_s, 600)) return false; }
        else if (argument == "--reconcile-grace-s") { if (!number(options.reconcile_grace_s, 120)) return false; }
        else if (argument == "--stop-timeout-s") { if (!number(options.stop_timeout_s, 600)) return false; }
        else if (argument == "--xochitl-timeout-s") { if (!number(options.xochitl_timeout_s, 600)) return false; }
        else if (argument == "--boot-timeout-s") { if (!number(options.boot_timeout_s, 600)) return false; }
        else if (argument == "--splash-timeout-ms") { if (!number(options.splash_timeout_ms, 10000)) return false; }
        else if (argument == "--no-grab") { options.no_grab = true; }
        else return false;
    }
    return true;
}

std::uint64_t monotonic_ns() {
    struct timespec value{};
    ::clock_gettime(CLOCK_MONOTONIC, &value);
    return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(value.tv_nsec);
}

void sleep_ms(unsigned milliseconds) {
    struct timespec interval{};
    interval.tv_sec = milliseconds / 1000U;
    interval.tv_nsec = static_cast<long>(milliseconds % 1000U) * 1'000'000L;
    ::nanosleep(&interval, nullptr);
}

struct CommandResult {
    int status{-1};
    std::string output;
    bool timed_out{false};
};

CommandResult run_command(const std::vector<std::string>& arguments,
                          unsigned timeout_ms = 0) {
    if (arguments.empty()) return {};
    int output_pipe[2]{};
    if (::pipe2(output_pipe, O_CLOEXEC) < 0) return {};
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(output_pipe[0]);
        ::close(output_pipe[1]);
        return {};
    }
    if (child == 0) {
        ::dup2(output_pipe[1], STDOUT_FILENO);
        ::dup2(output_pipe[1], STDERR_FILENO);
        ::close(output_pipe[0]);
        ::close(output_pipe[1]);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const auto& argument : arguments)
            argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        _exit(127);
    }
    ::close(output_pipe[1]);
    CommandResult result;
    const int descriptor_flags = ::fcntl(output_pipe[0], F_GETFL, 0);
    if (descriptor_flags < 0 ||
        ::fcntl(output_pipe[0], F_SETFL, descriptor_flags | O_NONBLOCK) < 0) {
        ::kill(child, SIGKILL);
        while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        ::close(output_pipe[0]);
        return result;
    }
    std::array<char, 4096> buffer{};
    const std::uint64_t deadline = timeout_ms == 0
        ? 0
        : monotonic_ns() + static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL;
    bool child_done = false;
    bool pipe_done = false;
    bool have_wait_status = false;
    int wait_status{};
    while (!child_done || !pipe_done) {
        while (!pipe_done) {
            const auto count = ::read(output_pipe[0], buffer.data(), buffer.size());
            if (count > 0) {
                const std::size_t room = result.output.size() < 65536
                    ? 65536 - result.output.size()
                    : 0;
                result.output.append(buffer.data(),
                                     std::min<std::size_t>(room,
                                         static_cast<std::size_t>(count)));
                continue;
            }
            if (count == 0) {
                pipe_done = true;
            } else if (errno == EINTR) {
                continue;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                pipe_done = true;
            }
            break;
        }
        if (!child_done) {
            const pid_t waited = ::waitpid(child, &wait_status, WNOHANG);
            if (waited == child) {
                child_done = true;
                have_wait_status = true;
            } else if (waited < 0 && errno == ECHILD) {
                child_done = true;
            }
        }
        if (child_done && pipe_done) break;

        const std::uint64_t now = monotonic_ns();
        if (!child_done && deadline != 0 && now >= deadline) {
            result.timed_out = true;
            ::kill(child, SIGKILL);
            pid_t waited;
            do {
                waited = ::waitpid(child, &wait_status, 0);
            } while (waited < 0 && errno == EINTR);
            have_wait_status = waited == child;
            child_done = true;
            continue;
        }
        int poll_timeout = 100;
        if (!child_done && deadline != 0) {
            const auto remaining_ms = static_cast<int>(
                std::min<std::uint64_t>((deadline - now + 999'999ULL) / 1'000'000ULL, 100));
            poll_timeout = std::max(1, remaining_ms);
        }
        pollfd descriptor{pipe_done ? -1 : output_pipe[0], POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, poll_timeout);
        if (ready < 0 && errno != EINTR) break;
    }
    ::close(output_pipe[0]);
    if (!child_done) {
        pid_t waited;
        do {
            waited = ::waitpid(child, &wait_status, 0);
        } while (waited < 0 && errno == EINTR);
        have_wait_status = waited == child;
    }
    if (!result.timed_out && have_wait_status && WIFEXITED(wait_status))
        result.status = WEXITSTATUS(wait_status);
    return result;
}

std::string find_systemctl() {
    for (const char* candidate : {"/bin/systemctl", "/usr/bin/systemctl"})
        if (::access(candidate, X_OK) == 0) return candidate;
    return "/usr/bin/systemctl";
}

const std::string systemctl_path = find_systemctl();

int systemctl(std::initializer_list<std::string> arguments) {
    std::vector<std::string> command{systemctl_path};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return run_command(command).status;
}

bool unit_active(const std::string& unit) {
    return systemctl({"-q", "is-active", unit}) == 0;
}

// Which unit owns the host radio during a stock session. OS 3.28 dropped the
// standalone wpa_supplicant.service and prepare_wifi.service in favour of
// NetworkManager, which drives its own templated wpa_supplicant@ instances, so
// stopping or restarting "wpa_supplicant" there is a no-op and the stock
// session comes up with no Wi-Fi. Resolve it from what this root actually
// ships rather than pinning a version, so one image serves either stock base.
const std::string& host_wifi_unit() {
    static const std::string unit = [] {
        for (const char* candidate : {"/usr/lib/systemd/system/NetworkManager.service",
                                      "/etc/systemd/system/NetworkManager.service"})
            if (::access(candidate, F_OK) == 0) return std::string("NetworkManager");
        return std::string("wpa_supplicant");
    }();
    return unit;
}

std::optional<std::string> unit_property(const std::string& unit,
                                         const std::string& property) {
    auto result = run_command({systemctl_path, "show", "-p", property,
                               "--value", unit});
    if (result.status != 0) return std::nullopt;
    while (!result.output.empty() &&
           (result.output.back() == '\n' || result.output.back() == '\r'))
        result.output.pop_back();
    return result.output;
}

// Reconciliation must not mistake a unit that is still starting for a dead
// one: treating an activating container as absent made the boot-time
// reconcile run a needless recovery against a healthy boot.
bool unit_running_or_starting(const std::string& unit) {
    const auto state = unit_property(unit, "ActiveState");
    return state && (*state == "active" || *state == "activating" ||
                     *state == "reloading");
}

pid_t unit_main_pid(const std::string& unit) {
    const auto value = unit_property(unit, "MainPID");
    if (!value) return 0;
    return static_cast<pid_t>(std::strtol(value->c_str(), nullptr, 10));
}

std::optional<unsigned long> unit_restart_count(const std::string& unit) {
    const auto value = unit_property(unit, "NRestarts");
    if (!value || value->empty()) return std::nullopt;
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(value->c_str(), &end, 10);
    if (errno != 0 || end == value->c_str() || *end != '\0')
        return std::nullopt;
    return parsed;
}

bool process_gone(pid_t pid, std::string_view expected_comm) {
    if (pid <= 1) return true;
    const std::string path = "/proc/" + std::to_string(pid) + "/comm";
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT;
    std::array<char, 64> buffer{};
    const auto count = ::read(fd, buffer.data(), buffer.size() - 1);
    ::close(fd);
    if (count <= 0) return false;
    std::string comm(buffer.data(), static_cast<std::size_t>(count));
    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r'))
        comm.pop_back();
    // Linux task comm is limited to 15 visible bytes. A mismatch means the
    // original process exited and its PID was reused; do not wait on the new
    // process or mistake it for a surviving panel owner.
    const std::string expected{expected_comm.substr(0, 15)};
    return comm != expected;
}

bool is_waveform_path(std::string_view path, const std::string& directory) {
    const std::string prefix = directory + "/";
    return path.starts_with(prefix) && path.size() > prefix.size() + 5 &&
           path.ends_with(".eink") && path.find("/../") == std::string_view::npos;
}

std::optional<std::string> process_waveform_path(pid_t pid,
                                                 const std::string& directory) {
    if (pid <= 1) return std::nullopt;
    const std::string fd_directory = "/proc/" + std::to_string(pid) + "/fd";
    if (DIR* entries = ::opendir(fd_directory.c_str())) {
        while (const dirent* entry = ::readdir(entries)) {
            if (entry->d_name[0] == '.') continue;
            const std::string link = fd_directory + "/" + entry->d_name;
            std::array<char, 4096> target{};
            const auto count = ::readlink(link.c_str(), target.data(), target.size() - 1);
            if (count <= 0) continue;
            const std::string candidate(target.data(), static_cast<std::size_t>(count));
            if (is_waveform_path(candidate, directory)) {
                ::closedir(entries);
                return candidate;
            }
        }
        ::closedir(entries);
    }

    // Some loaders mmap the table and close its descriptor. A file-backed map
    // still carries the exact path in /proc while xochitl owns the panel.
    std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    const std::string prefix = directory + "/";
    while (std::getline(maps, line)) {
        const auto offset = line.find(prefix);
        if (offset == std::string::npos) continue;
        const std::string candidate = line.substr(offset);
        if (is_waveform_path(candidate, directory)) return candidate;
    }
    return std::nullopt;
}

std::optional<std::string> most_cached_waveform(const std::string& directory) {
    DIR* entries = ::opendir(directory.c_str());
    if (entries == nullptr) return std::nullopt;
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        ::closedir(entries);
        return std::nullopt;
    }
    std::optional<std::string> best_path;
    std::size_t best_resident_pages = 0;
    while (const dirent* entry = ::readdir(entries)) {
        const std::string name = entry->d_name;
        if (!name.ends_with(".eink")) continue;
        const std::string path = directory + "/" + name;
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat metadata{};
        if (::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
            metadata.st_size <= 0) {
            ::close(fd);
            continue;
        }
        const std::size_t size = static_cast<std::size_t>(metadata.st_size);
        void* mapping = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mapping == MAP_FAILED) continue;
        const std::size_t pages =
            (size + static_cast<std::size_t>(page_size) - 1) /
            static_cast<std::size_t>(page_size);
        std::vector<unsigned char> residency(pages);
        std::size_t resident_pages = 0;
        if (::mincore(mapping, size, residency.data()) == 0) {
            for (const unsigned char page : residency)
                if ((page & 1U) != 0) ++resident_pages;
        }
        ::munmap(mapping, size);
        if (resident_pages > best_resident_pages) {
            best_resident_pages = resident_pages;
            best_path = path;
        }
    }
    ::closedir(entries);
    return best_resident_pages == 0 ? std::nullopt : best_path;
}

pid_t spawn_waveform_readahead(pid_t xochitl_pid, const std::string& directory) {
    auto waveform = process_waveform_path(xochitl_pid, directory);
    if (!waveform) waveform = most_cached_waveform(directory);
    if (!waveform) {
        std::cerr << "sessiond: waveform readahead skipped; active table was not discoverable\n";
        return -1;
    }
    const pid_t child = ::fork();
    if (child != 0) {
        if (child > 0)
            std::cerr << "sessiond: waveform readahead started: " << *waveform << '\n';
        return child;
    }
    const std::uint64_t started = monotonic_ns();
    const int fd = ::open(waveform->c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) _exit(1);
    static_cast<void>(::posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED));
    std::array<char, 128 * 1024> buffer{};
    std::uint64_t total = 0;
    for (;;) {
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count > 0) {
            total += static_cast<std::uint64_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        ::close(fd);
        if (count < 0) _exit(1);
        break;
    }
    const auto elapsed = (monotonic_ns() - started) / 1'000'000ULL;
    ::dprintf(STDERR_FILENO,
              "sessiond: waveform readahead complete bytes=%llu elapsed_ms=%llu\n",
              static_cast<unsigned long long>(total),
              static_cast<unsigned long long>(elapsed));
    _exit(0);
}

bool wait_readahead(pid_t child, unsigned timeout_ms) {
    if (child <= 0) return false;
    int status{};
    const std::uint64_t deadline =
        monotonic_ns() + static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL;
    pid_t waited = 0;
    while (monotonic_ns() < deadline) {
        waited = ::waitpid(child, &status, WNOHANG);
        if (waited == child || (waited < 0 && errno == ECHILD)) break;
        if (waited < 0 && errno != EINTR) break;
        sleep_ms(25);
    }
    if (waited == 0) {
        // Readahead is only an experiment and may never lengthen the panel's
        // ownerless window indefinitely. A local regular-file read should be
        // done long before this; abandon it if storage is unhealthy.
        ::kill(child, SIGKILL);
        do {
            waited = ::waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// runc's own view: "running", "paused", "stopped", or empty when the
// container does not exist.
std::string container_status(const Options& options) {
    auto result = run_command({options.runc, "state", options.container});
    if (result.status != 0) return {};
    const auto key = result.output.find("\"status\"");
    if (key == std::string::npos) return {};
    const auto open = result.output.find('"', result.output.find(':', key));
    if (open == std::string::npos) return {};
    const auto close = result.output.find('"', open + 1);
    if (close == std::string::npos) return {};
    return result.output.substr(open + 1, close - open - 1);
}

// Where the kernel itself reports whether the container is frozen. An empty
// path means no freezer is usable, which is what makes the warm tier fall back
// to cold.
struct FreezerProbe {
    std::string path;
    // cgroup v2 cgroup.events rather than the v1 freezer.state file.
    bool unified{false};
};

// On the v1 layout the freezer hierarchy is flat under its mount point and
// runc names the cgroup after the container. On the unified layout the
// container's own cgroup carries the freeze control and its state.
FreezerProbe freezer_probe(const Options& options) {
    const std::string legacy =
        options.freezer_root + "/" + options.container + "/freezer.state";
    if (::access(legacy.c_str(), R_OK) == 0) return {legacy, false};
    const std::string control = options.unified_container_cgroup + "/cgroup.freeze";
    const std::string events = options.unified_container_cgroup + "/cgroup.events";
    if (::access(control.c_str(), F_OK) == 0 && ::access(events.c_str(), R_OK) == 0)
        return {events, true};
    return {};
}

std::string read_first_line(const std::string& path) {
    std::ifstream input(path);
    std::string value;
    if (input) std::getline(input, value);
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    return value;
}

std::string read_file_limited(const std::string& path,
                              std::size_t maximum = 1024 * 1024) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string content;
    std::array<char, 8192> buffer{};
    while (content.size() < maximum) {
        const auto room = std::min(buffer.size(), maximum - content.size());
        const auto count = ::read(fd, buffer.data(), room);
        if (count > 0) {
            content.append(buffer.data(), static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
    return content;
}

// True only when the kernel positively reports the requested state.
bool kernel_confirms_freezer(const FreezerProbe& probe, bool frozen) {
    if (probe.path.empty()) return false;
    if (!probe.unified)
        return read_first_line(probe.path) == (frozen ? "FROZEN" : "THAWED");
    const auto state = session::cgroup_events_frozen(read_file_limited(probe.path, 4096));
    return state.has_value() && *state == frozen;
}

// On the unified layout a freeze that runc gave up on stays requested:
// `runc pause` returns an error after its own wait with cgroup.freeze still
// set, and `runc state` and `runc resume` then fail while the subtree is
// still settling. The control file is the only reliable record of that state.
bool unified_freeze_pending(const Options& options) {
    return session::cgroup_freeze_requested(
        read_file_limited(options.unified_container_cgroup + "/cgroup.freeze", 16));
}

// Withdraw a freeze request through the kernel control itself. Returns true
// when a pending request was found and cleared.
bool withdraw_unified_freeze(const Options& options) {
    if (!unified_freeze_pending(options)) return false;
    const std::string control = options.unified_container_cgroup + "/cgroup.freeze";
    const int fd = ::open(control.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        std::cerr << "sessiond: cannot withdraw a pending cgroup freeze: "
                  << std::strerror(errno) << "\n";
        return false;
    }
    const auto written = ::write(fd, "0", 1);
    const int write_errno = errno;
    ::close(fd);
    if (written != 1) {
        std::cerr << "sessiond: cannot withdraw a pending cgroup freeze: "
                  << std::strerror(write_errno) << "\n";
        return false;
    }
    std::cerr << "sessiond: withdrew a pending cgroup freeze that runc left behind\n";
    return true;
}

// Thaw the guest by every means available. runc is asked first so its own
// bookkeeping stays consistent; a freeze request that survives it on the
// unified layout is withdrawn directly. Best effort: callers verify the
// outcome where it matters.
void release_guest_freeze(const Options& options) {
    run_command({options.runc, "resume", options.container}, 15000);
    withdraw_unified_freeze(options);
}

bool regular_nonempty_file(const std::string& path) {
    struct stat metadata{};
    return ::stat(path.c_str(), &metadata) == 0 && S_ISREG(metadata.st_mode) &&
           metadata.st_size > 0 && ::access(path.c_str(), R_OK) == 0;
}

bool directory_path(const std::string& path) {
    struct stat metadata{};
    return ::stat(path.c_str(), &metadata) == 0 && S_ISDIR(metadata.st_mode);
}

std::string parent_directory(const std::string& path) {
    const auto separator = path.find_last_of('/');
    if (separator == std::string::npos) return {};
    if (separator == 0) return "/";
    return path.substr(0, separator);
}

session::Observed observe_sessions() {
    return {unit_running_or_starting("rm-android-container"),
            unit_running_or_starting("rm-android-displayd"),
            unit_active("xochitl")};
}

bool runtime_unit_masked(std::string_view unit) {
    const std::string path = "/run/systemd/system/" + std::string(unit);
    std::array<char, 64> target{};
    const auto count = ::readlink(path.c_str(), target.data(), target.size() - 1);
    return count == static_cast<ssize_t>(std::strlen("/dev/null")) &&
           std::string_view(target.data(), static_cast<std::size_t>(count)) == "/dev/null";
}

bool symlink_target_is(const std::string& path, std::string_view expected) {
    std::array<char, 4096> target{};
    const auto count = ::readlink(path.c_str(), target.data(), target.size() - 1);
    return count >= 0 && static_cast<std::size_t>(count) == expected.size() &&
           std::string_view(target.data(), static_cast<std::size_t>(count)) == expected;
}

bool write_whole_file(const std::string& path, std::string_view content) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = true;
    std::size_t offset = 0;
    while (offset < content.size()) {
        const auto count = ::write(fd, content.data() + offset, content.size() - offset);
        if (count <= 0) { ok = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    ::close(fd);
    return ok;
}

bool write_atomic_file(const std::string& path, std::string_view content) {
    const std::string temporary = path + ".tmp";
    ::unlink(temporary.c_str());
    if (!write_whole_file(temporary, content)) {
        ::unlink(temporary.c_str());
        return false;
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

bool touch_file(const std::string& path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

// The wake-lock interface ignores short writes; best effort like takeover.sh.
void kernel_wake_lock_named(const char* name, bool acquire) {
    const char* path = acquire ? "/sys/power/wake_lock" : "/sys/power/wake_unlock";
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    (void)!::write(fd, name, std::strlen(name));
    ::close(fd);
}

void kernel_wake_lock(bool acquire) {
    kernel_wake_lock_named(wake_lock_name, acquire);
}

// Builds before the attended suspend validation held this lock for the whole
// stock session. Named sysfs wake locks survive their owning process, so every
// new broker explicitly releases it while adopting either session. Never
// acquire it again: the shared 6.12 kernel now has repeated suspend/resume
// coverage on both targets, and keeping it made Xochitl wake its own display
// after six predictably failed sleep attempts.
constexpr char legacy_stock_session_lock[] = "rm-session-stock";

// Owns the physical power key for the stock session. Short presses are
// replayed through a uinput device so xochitl still sleeps and wakes; a long
// press asks for the Android session back. Production acquisition is
// fail-closed; --no-grab is the explicit diagnostic observe-only mode.
struct PowerKey {
    int event_fd{-1};
    int uinput_fd{-1};
    bool grabbed{false};
    bool key_down{false};
    // Kernel timestamps of the press and previous-release edges. Durations
    // must come from the events themselves: reading both edges in one burst
    // (scheduling, or a queue flush around a resume) collapses read-time
    // deltas to ~0 ms, which turned a deliberate 2 s hold into a "short"
    // press and put xochitl - and the whole host - to sleep instead of
    // switching back.
    std::uint64_t pressed_at_us{0};
    std::uint64_t last_release_us{0};
    bool previous_was_short{false};

    void replay_short_press() const {
        if (uinput_fd < 0) return;
        const auto emit = [&](unsigned short type, unsigned short code, int value) {
            struct input_event event{};
            event.type = type;
            event.code = code;
            event.value = value;
            (void)!::write(uinput_fd, &event, sizeof(event));
        };
        emit(EV_KEY, KEY_POWER, 1);
        emit(EV_SYN, SYN_REPORT, 0);
        emit(EV_KEY, KEY_POWER, 0);
        emit(EV_SYN, SYN_REPORT, 0);
    }

    bool acquire(const Options& options) {
        release(options);
        event_fd = ::open(options.power_device.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (event_fd < 0) return false;
        // Monotonic event timestamps so press durations are well defined
        // even across clock adjustments; best effort, the delta of two
        // same-clock stamps is what matters.
        int clock_id = CLOCK_MONOTONIC;
        ::ioctl(event_fd, EVIOCSCLOCKID, &clock_id);
        // Discard anything queued before the session owned the key.
        struct input_event drained{};
        while (::read(event_fd, &drained, sizeof(drained)) > 0) {}
        pressed_at_us = 0;
        last_release_us = 0;
        previous_was_short = false;
        if (options.no_grab) {
            key_down = false;
            return true;
        }
        if (::ioctl(event_fd, EVIOCGRAB, 1) != 0) {
            release(options);
            return false;
        }
        grabbed = true;
        {
            uinput_fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            if (uinput_fd >= 0) {
                bool ok = ::ioctl(uinput_fd, UI_SET_EVBIT, EV_KEY) == 0 &&
                          ::ioctl(uinput_fd, UI_SET_KEYBIT, KEY_POWER) == 0;
                struct uinput_setup setup{};
                setup.id.bustype = BUS_VIRTUAL;
                std::snprintf(setup.name, sizeof(setup.name), "rm-session-power");
                ok = ok && ::ioctl(uinput_fd, UI_DEV_SETUP, &setup) == 0 &&
                     ::ioctl(uinput_fd, UI_DEV_CREATE) == 0;
                if (!ok) {
                    ::close(uinput_fd);
                    uinput_fd = -1;
                }
            }
            if (uinput_fd < 0) {
                // A grab without replay would eat xochitl's sleep/wake key.
                // Abort the transition instead of exposing the real key.
                release(options);
                return false;
            }
        }
        key_down = false;
        return true;
    }

    void release(const Options& options) {
        (void)options;
        if (uinput_fd >= 0) {
            ::ioctl(uinput_fd, UI_DEV_DESTROY);
            ::close(uinput_fd);
            uinput_fd = -1;
        }
        if (event_fd >= 0) {
            if (grabbed) ::ioctl(event_fd, EVIOCGRAB, 0);
            ::close(event_fd);
            event_fd = -1;
        }
        grabbed = false;
        key_down = false;
        pressed_at_us = 0;
        last_release_us = 0;
        previous_was_short = false;
    }
};

struct Broker {
    Options options;
    session::Machine machine;
    PowerKey power_key;
    std::string last_error;
    std::optional<session::State> published_state;
    std::string guest_notice;
    bool guest_notice_loaded{false};
    bool guest_notice_error{false};
    session::GuestSettleGate guest_settle;
    std::uint64_t android_start_queued_ns{};
    // When the guest was frozen, so the return can decide whether the freeze
    // outlived the configured ceiling. Zero means "not frozen by us".
    std::uint64_t frozen_since_ns{};
    // The frontlight level Android was showing when it last owned the panel.
    // Xochitl drives the same single backlight device during a stock session,
    // so the hardware comes back holding *its* value - and nothing on the
    // Android side re-pushes: LightsService only writes when the brightness
    // setting changes, which is why the level used to stay wrong until the
    // slider was touched. Captured on the way out, re-applied on the way in.
    std::string android_brightness;

    Broker(const Options& options_in, session::State initial)
        : options(options_in),
          machine(initial,
                  {static_cast<std::uint64_t>(options_in.cooldown_s) * 1'000'000'000ULL,
                   60'000'000'000ULL, 600'000'000'000ULL}) {}

    void ensure_inhibit_dir() const {
        ::mkdir(options.inhibit_dir.c_str(), 0755);
    }

    std::string inhibit_path(const char* name) const {
        return options.inhibit_dir + "/" + name;
    }

    std::string session_path(const char* name) const {
        const auto separator = options.state_file.find_last_of('/');
        if (separator == std::string::npos) return name;
        return options.state_file.substr(0, separator + 1) + name;
    }

    struct XoviPreparation {
        bool fatal{false};
        bool bundled{true};
        std::string detail;
    };

    struct XoviRuntime {
        std::string library;
        std::string service_root;
        bool bundled{true};
    };

    std::string xovi_owner_marker() const {
        return session_path("xovi-dropin-owned");
    }

    std::string xovi_overlay_cleanup_marker() const {
        return session_path("xovi-overlay-cleanup-allowed");
    }

    std::string xovi_menu_ready_marker() const {
        return session_path("menu-bridge-ready");
    }

    std::string user_xovi_bridge_path() const {
        return options.xovi_service_root +
               "/extensions.d/rm-android-session-bridge.so";
    }

    std::string user_xovi_qrb_path() const {
        return options.xovi_service_root +
               "/extensions.d/qt-resource-rebuilder.so";
    }

    std::string user_xovi_menu_patch_path() const {
        return options.xovi_service_root +
               "/exthome/qt-resource-rebuilder/remarkable-android-menu.qmd";
    }

    XoviRuntime bundled_xovi_runtime() const {
        return {options.bundled_xovi_library,
                options.bundled_xovi_service_root, true};
    }

    XoviRuntime user_xovi_runtime() const {
        return {options.xovi_library, options.xovi_service_root, false};
    }

    bool bundled_xovi_layout_available() const {
        return regular_nonempty_file(options.bundled_xovi_library) &&
               regular_nonempty_file(options.bundled_xovi_bridge) &&
               regular_nonempty_file(options.bundled_xovi_menu_patch) &&
               regular_nonempty_file(
                   options.bundled_xovi_service_root +
                   "/extensions.d/qt-resource-rebuilder.so") &&
               directory_path(options.bundled_xovi_service_root +
                              "/extensions.d") &&
               directory_path(options.bundled_xovi_service_root + "/exthome");
    }

    bool user_xovi_layout_available() const {
        return regular_nonempty_file(options.xovi_library) &&
               directory_path(options.xovi_service_root) &&
               directory_path(options.xovi_service_root + "/extensions.d") &&
               directory_path(options.xovi_service_root + "/exthome") &&
               regular_nonempty_file(user_xovi_qrb_path()) &&
               directory_path(parent_directory(user_xovi_menu_patch_path()));
    }

    bool user_xovi_menu_links_present() const {
        return symlink_target_is(user_xovi_bridge_path(),
                                 options.bundled_xovi_bridge) &&
               symlink_target_is(user_xovi_menu_patch_path(),
                                 options.bundled_xovi_menu_patch);
    }

    bool cleanup_user_xovi_menu_links() {
        for (const auto& [path, target] :
             std::array<std::pair<std::string, std::string>, 2>{{
                 {user_xovi_menu_patch_path(), options.bundled_xovi_menu_patch},
                 {user_xovi_bridge_path(), options.bundled_xovi_bridge},
             }}) {
            if (symlink_target_is(path, target) && ::unlink(path.c_str()) != 0) {
                last_error = "cannot remove the broker-owned XOVI menu link";
                return false;
            }
        }
        return true;
    }

    bool stage_user_xovi_menu_links(std::string& detail) {
        detail.clear();
        if (!user_xovi_layout_available()) {
            detail = "owner XOVI lacks the compatible resource rebuilder layout";
            return false;
        }
        if (!cleanup_user_xovi_menu_links()) {
            detail = last_error;
            return false;
        }

        const std::array<std::pair<std::string, std::string>, 2> links{{
            {user_xovi_bridge_path(), options.bundled_xovi_bridge},
            {user_xovi_menu_patch_path(), options.bundled_xovi_menu_patch},
        }};
        std::size_t created = 0;
        for (const auto& [path, target] : links) {
            struct stat metadata{};
            if (::lstat(path.c_str(), &metadata) == 0) {
                detail = "an owner-managed XOVI file blocks the Android menu link";
                break;
            }
            if (errno != ENOENT || ::symlink(target.c_str(), path.c_str()) != 0) {
                detail = "cannot stage the Android menu in the owner XOVI tree";
                break;
            }
            ++created;
        }
        if (created == links.size()) return true;
        while (created > 0) {
            --created;
            if (symlink_target_is(links[created].first, links[created].second))
                ::unlink(links[created].first.c_str());
        }
        return false;
    }

    std::optional<XoviRuntime> owned_xovi_runtime() const {
        const std::string kind = read_first_line(xovi_owner_marker());
        if (kind == "bundled") return bundled_xovi_runtime();
        if (kind == "user") return user_xovi_runtime();
        // Upgrade compatibility: releases before the mandatory direct menu
        // used an empty ownership marker and only the owner XOVI paths. Accept
        // that exact old fragment long enough to remove it safely; it will not
        // pass active-session verification because it has no bridge marker.
        if (kind.empty() && ::access(xovi_owner_marker().c_str(), F_OK) == 0) {
            const auto legacy = rm::android::xovi::make_dropin(
                options.xovi_library, options.xovi_service_root);
            if (legacy && read_file_limited(options.xovi_dropin) == *legacy)
                return user_xovi_runtime();
        }
        return std::nullopt;
    }

    std::string xovi_appload_runtime_path() const {
        return session_path("appload-switch-to-android");
    }

    std::string xovi_appload_link_path() const {
        std::string path = options.xovi_appload_directory;
        if (!path.empty() && path.back() != '/') path.push_back('/');
        path.append("remarkable-android");
        return path;
    }

    bool xovi_appload_payload_available() const {
        // The bundle is an AppLoad application: a QML frontend that shows the
        // switching artwork immediately, plus the request-publishing backend
        // AppLoad starts as backend/entry. All three pieces must be present
        // or the launcher entry would render dead chrome.
        return directory_path(options.xovi_appload_launcher) &&
               regular_nonempty_file(options.xovi_appload_launcher +
                                     "/manifest.json") &&
               regular_nonempty_file(options.xovi_appload_launcher +
                                     "/resources.rcc") &&
               ::access((options.xovi_appload_launcher +
                         "/backend/entry").c_str(), X_OK) == 0;
    }

    bool xovi_appload_launcher_present() const {
        return symlink_target_is(xovi_appload_runtime_path(),
                                 options.xovi_appload_launcher) &&
               symlink_target_is(xovi_appload_link_path(),
                                 xovi_appload_runtime_path());
    }

    // AppLoad follows directory symlinks and ignores a broken one. Keep the
    // persistent-home link pointed at a /run target so the shortcut exists
    // only during this broker-owned stock session. A reboot into the real
    // stock slot clears /run and therefore cannot expose a dead control.
    bool stage_xovi_appload_launcher(std::string& detail) {
        detail.clear();
        if (!xovi_appload_payload_available()) {
            detail = "the packaged AppLoad Android launcher is unavailable";
            return false;
        }
        if (!directory_path(options.xovi_appload_directory)) {
            detail = "AppLoad is not installed in the XOVI service tree";
            return false;
        }

        const std::string runtime_path = xovi_appload_runtime_path();
        const std::string link_path = xovi_appload_link_path();
        struct stat metadata{};
        bool created_runtime = false;
        if (::lstat(runtime_path.c_str(), &metadata) == 0) {
            if (!S_ISLNK(metadata.st_mode) ||
                !symlink_target_is(runtime_path, options.xovi_appload_launcher)) {
                detail = "an unowned runtime path blocks the AppLoad Android launcher";
                return false;
            }
        } else if (errno != ENOENT ||
                   ::symlink(options.xovi_appload_launcher.c_str(),
                             runtime_path.c_str()) != 0) {
            detail = "cannot stage the runtime AppLoad Android launcher";
            return false;
        } else {
            created_runtime = true;
        }

        if (::lstat(link_path.c_str(), &metadata) == 0) {
            if (!S_ISLNK(metadata.st_mode) ||
                !symlink_target_is(link_path, runtime_path)) {
                if (created_runtime) ::unlink(runtime_path.c_str());
                detail = "an existing AppLoad entry owns the Android launcher name";
                return false;
            }
        } else if (errno != ENOENT ||
                   ::symlink(runtime_path.c_str(), link_path.c_str()) != 0) {
            if (created_runtime) ::unlink(runtime_path.c_str());
            detail = "cannot expose the Android launcher to AppLoad";
            return false;
        }
        return true;
    }

    bool cleanup_xovi_appload_launcher() {
        const std::string runtime_path = xovi_appload_runtime_path();
        const std::string link_path = xovi_appload_link_path();
        if (symlink_target_is(link_path, runtime_path) &&
            ::unlink(link_path.c_str()) != 0) {
            last_error = "cannot remove the broker-owned AppLoad Android launcher";
            return false;
        }
        if (symlink_target_is(runtime_path, options.xovi_appload_launcher) &&
            ::unlink(runtime_path.c_str()) != 0) {
            last_error = "cannot remove the runtime AppLoad Android launcher";
            return false;
        }
        return true;
    }

    void write_xovi_status(std::string_view state, std::string_view detail = {}) const {
        std::string content{state};
        content.push_back('\n');
        if (!detail.empty()) {
            content.append(detail);
            content.push_back('\n');
        }
        if (!write_atomic_file(session_path("xovi-status"), content))
            std::cerr << "sessiond: cannot publish XOVI status\n";
    }

    bool xovi_requested() const {
        return rm::android::xovi::preference_enabled(
            read_first_line(options.xovi_preference));
    }

    rm::android::xovi::DropinMount xovi_mount_state() const {
        return rm::android::xovi::classify_dropin_mount(
            read_file_limited("/proc/self/mountinfo"),
            parent_directory(options.xovi_guard));
    }

    bool xovi_guard_valid() const {
        return rm::android::xovi::guard_content_valid(
            read_file_limited(options.xovi_guard), options.flag_file,
            "rm-android-displayd.service");
    }

    std::optional<std::string> expected_xovi_dropin() const {
        const auto runtime = owned_xovi_runtime();
        if (!runtime) return std::nullopt;
        return rm::android::xovi::make_dropin(runtime->library,
                                              runtime->service_root);
    }

    bool owned_xovi_dropin_present() const {
        if (::access(xovi_owner_marker().c_str(), F_OK) != 0) return false;
        struct stat metadata{};
        if (::lstat(options.xovi_dropin.c_str(), &metadata) != 0 ||
            !S_ISREG(metadata.st_mode))
            return false;
        const auto expected = expected_xovi_dropin();
        return expected && read_file_limited(options.xovi_dropin) == *expected;
    }

    bool ensure_xovi_dropin_directory() {
        const std::string directory = parent_directory(options.xovi_dropin);
        struct stat metadata{};
        if (::lstat(directory.c_str(), &metadata) == 0)
            return S_ISDIR(metadata.st_mode);
        if (errno != ENOENT || !directory_path(parent_directory(directory)) ||
            ::mkdir(directory.c_str(), 0755) != 0) {
            last_error = "cannot create the XOVI runtime drop-in directory";
            return false;
        }
        return true;
    }

    bool cleanup_owned_xovi_dropin() {
        const std::string marker = xovi_owner_marker();
        const bool marked = ::access(marker.c_str(), F_OK) == 0;
        struct stat metadata{};
        const bool exists = ::lstat(options.xovi_dropin.c_str(), &metadata) == 0;
        if (!exists) {
            if (errno != ENOENT) {
                last_error = "cannot inspect the XOVI runtime drop-in";
                return false;
            }
            // The file can be gone while PID 1 still holds its parsed unit
            // state if a previous daemon died between unlink and reload.
            if (marked) {
                if (systemctl({"daemon-reload"}) != 0) {
                    last_error = "cannot flush a stale XOVI runtime drop-in";
                    return false;
                }
                ::unlink(marker.c_str());
            }
            return true;
        }
        const auto expected = expected_xovi_dropin();
        if (!marked || !S_ISREG(metadata.st_mode) || !expected ||
            read_file_limited(options.xovi_dropin) != *expected) {
            last_error = "refusing to remove an unowned XOVI runtime drop-in";
            return false;
        }
        if (::unlink(options.xovi_dropin.c_str()) != 0 ||
            systemctl({"daemon-reload"}) != 0) {
            last_error = "cannot remove the XOVI runtime drop-in";
            return false;
        }
        ::unlink(marker.c_str());
        return true;
    }

    // If somebody ran upstream xovi/start, its tmpfs hides zz-rm-session.conf.
    // The helper is deliberately a separate systemd service: sessiond has a
    // ProtectSystem mount namespace, while a manager-spawned unsandboxed
    // oneshot performs the unmount in PID 1's namespace where it matters.
    bool remove_upstream_xovi_overlay() {
        const std::string cleanup_marker = xovi_overlay_cleanup_marker();
        // A daemon crash between arming and starting the helper must not leave
        // a reusable authorization behind. Re-arm it only after this call has
        // re-validated the exact mount and the absence of a live owner.
        ::unlink(cleanup_marker.c_str());
        const auto mount = xovi_mount_state();
        if (mount == rm::android::xovi::DropinMount::none) return true;
        if (mount == rm::android::xovi::DropinMount::foreign) {
            last_error = "a foreign mount hides the xochitl safety drop-ins";
            return false;
        }
        if (unit_active("xochitl")) {
            last_error = "cannot remove the upstream XOVI overlay while xochitl is running";
            return false;
        }
        if (!touch_file(cleanup_marker)) {
            last_error = "cannot authorize the XOVI overlay cleanup helper";
            return false;
        }
        systemctl({"reset-failed", options.xovi_overlay_cleanup_unit});
        const int cleanup_result =
            systemctl({"start", options.xovi_overlay_cleanup_unit});
        ::unlink(cleanup_marker.c_str());
        if (cleanup_result != 0 ||
            xovi_mount_state() != rm::android::xovi::DropinMount::none ||
            systemctl({"daemon-reload"}) != 0) {
            last_error = "cannot remove the upstream XOVI drop-in overlay";
            return false;
        }
        std::cerr << "sessiond: removed the unsafe upstream XOVI tmpfs overlay\n";
        return true;
    }

    bool effective_unit_has_unowned_xovi() const {
        const auto environment = unit_property("xochitl", "Environment");
        if (!environment) return true;
        return environment->find("LD_PRELOAD=") != std::string::npos ||
               environment->find("XOVI_ROOT=") != std::string::npos;
    }

    XoviPreparation prepare_xovi(bool force_bundled = false) {
        if (!remove_upstream_xovi_overlay())
            return {true, true, last_error};
        if (!xovi_guard_valid()) {
            last_error = "the xochitl session safety gate is missing or incomplete";
            return {true, true, last_error};
        }

        // Clean a previous broker-owned generation while its runtime marker
        // still identifies the exact drop-in bytes. Never remove a foreign
        // drop-in or owner-managed extension file.
        struct stat previous_dropin{};
        if (::access(xovi_owner_marker().c_str(), F_OK) == 0 ||
            ::lstat(options.xovi_dropin.c_str(), &previous_dropin) == 0) {
            if (!cleanup_owned_xovi_dropin())
                return {true, true, last_error};
        }

        const bool launcher_cleanup_ok = cleanup_xovi_appload_launcher();
        const std::string launcher_cleanup_error =
            launcher_cleanup_ok ? std::string{} : last_error;
        if (!launcher_cleanup_ok) {
            std::cerr << "sessiond: " << launcher_cleanup_error
                      << "; continuing with the direct Android menu\n";
            last_error.clear();
        }
        if (!cleanup_user_xovi_menu_links())
            return {true, true, last_error};

        if (!bundled_xovi_layout_available()) {
            last_error = "the packaged Android return-menu runtime is unavailable";
            write_xovi_status("error", last_error);
            return {true, true, last_error};
        }

        XoviRuntime runtime = bundled_xovi_runtime();
        std::string detail;
        if (!force_bundled && xovi_requested()) {
            std::string user_detail;
            if (stage_user_xovi_menu_links(user_detail)) {
                runtime = user_xovi_runtime();
                detail = "owner extensions plus verified Android return menu";
            } else {
                detail = user_detail + "; using the packaged return-menu runtime";
                std::cerr << "sessiond: " << detail << '\n';
                last_error.clear();
            }
        } else if (force_bundled) {
            detail = "packaged return-menu recovery runtime";
        } else {
            detail = "packaged return menu; owner extensions disabled";
        }

        const auto content = rm::android::xovi::make_dropin(
            runtime.library, runtime.service_root);
        if (!content) {
            last_error = "the configured XOVI paths are unsafe for a systemd drop-in";
            static_cast<void>(cleanup_user_xovi_menu_links());
            return {true, runtime.bundled, last_error};
        }
        struct stat existing{};
        const bool dropin_exists = ::lstat(options.xovi_dropin.c_str(), &existing) == 0;
        if (dropin_exists) {
            last_error = "an unowned XOVI runtime drop-in already exists";
            static_cast<void>(cleanup_user_xovi_menu_links());
            return {true, runtime.bundled, last_error};
        }
        if (effective_unit_has_unowned_xovi()) {
            last_error = "xochitl already has an unowned preload environment";
            static_cast<void>(cleanup_user_xovi_menu_links());
            return {true, runtime.bundled, last_error};
        }

        const std::string runtime_kind = runtime.bundled ? "bundled\n" : "user\n";
        if (!ensure_xovi_dropin_directory() ||
            !write_atomic_file(xovi_owner_marker(), runtime_kind) ||
            !write_atomic_file(options.xovi_dropin, *content)) {
            ::unlink(xovi_owner_marker().c_str());
            ::unlink(options.xovi_dropin.c_str());
            static_cast<void>(cleanup_user_xovi_menu_links());
            last_error = "cannot stage the XOVI runtime drop-in";
            return {true, runtime.bundled, last_error};
        }
        if (systemctl({"daemon-reload"}) != 0) {
            const std::string failure = "systemd rejected the XOVI runtime drop-in";
            static_cast<void>(cleanup_owned_xovi_dropin());
            static_cast<void>(cleanup_user_xovi_menu_links());
            last_error = failure;
            return {true, runtime.bundled, last_error};
        }
        const auto dropins = unit_property("xochitl", "DropInPaths");
        if (!dropins || dropins->find(options.xovi_guard) == std::string::npos ||
            dropins->find(options.xovi_dropin) == std::string::npos) {
            const std::string failure = "systemd did not load both xochitl safety drop-ins";
            static_cast<void>(cleanup_owned_xovi_dropin());
            static_cast<void>(cleanup_user_xovi_menu_links());
            last_error = failure;
            return {true, runtime.bundled, last_error};
        }
        if (!runtime.bundled && launcher_cleanup_ok) {
            std::string launcher_detail;
            if (!stage_xovi_appload_launcher(launcher_detail))
                std::cerr << "sessiond: " << launcher_detail
                          << "; the direct Android menu remains available\n";
        }
        ::unlink(xovi_menu_ready_marker().c_str());
        write_xovi_status("staged", detail);
        return {false, runtime.bundled, detail};
    }

    bool verify_active_xovi() {
        if (xovi_mount_state() != rm::android::xovi::DropinMount::none ||
            !xovi_guard_valid() || !owned_xovi_dropin_present() ||
            !unit_active("xochitl") || unit_active("rm-android-displayd"))
            return false;
        const auto runtime = owned_xovi_runtime();
        if (!runtime) return false;
        const auto dropins = unit_property("xochitl", "DropInPaths");
        const auto configured_environment = unit_property("xochitl", "Environment");
        if (!dropins || dropins->find(options.xovi_guard) == std::string::npos ||
            dropins->find(options.xovi_dropin) == std::string::npos ||
            !configured_environment ||
            configured_environment->find("LD_PRELOAD=" + runtime->library) ==
                std::string::npos ||
            configured_environment->find(
                "XOVI_ROOT=" + rm::android::xovi::service_root_environment(
                                   runtime->service_root)) == std::string::npos)
            return false;
        const pid_t pid = unit_main_pid("xochitl");
        if (pid <= 1) return false;
        const std::string environment =
            read_file_limited("/proc/" + std::to_string(pid) + "/environ");
        const std::string maps =
            read_file_limited("/proc/" + std::to_string(pid) + "/maps");
        return rm::android::xovi::process_environment_matches(
                   environment, runtime->library, runtime->service_root) &&
               rm::android::xovi::process_maps_library(maps, runtime->library) &&
               (rm::android::xovi::process_maps_library(
                    maps, options.bundled_xovi_bridge) ||
                (!runtime->bundled && rm::android::xovi::process_maps_library(
                    maps, user_xovi_bridge_path()))) &&
               read_first_line(xovi_menu_ready_marker()) == std::to_string(pid);
    }

    bool stock_xovi_state_safe() {
        if (xovi_mount_state() != rm::android::xovi::DropinMount::none ||
            !xovi_guard_valid()) {
            last_error = "the running stock session has lost its xochitl safety gate";
            return false;
        }
        const bool owned = owned_xovi_dropin_present();
        const pid_t pid = unit_main_pid("xochitl");
        const std::string maps = pid > 1
            ? read_file_limited("/proc/" + std::to_string(pid) + "/maps")
            : std::string{};
        const std::string environment = pid > 1
            ? read_file_limited("/proc/" + std::to_string(pid) + "/environ")
            : std::string{};
        const auto runtime = owned_xovi_runtime();
        const bool xovi_loaded = runtime &&
            rm::android::xovi::process_maps_library(maps, runtime->library);
        const bool any_xovi_environment =
            environment.find("XOVI_ROOT=") != std::string::npos ||
            environment.find("LD_PRELOAD=") != std::string::npos;
        if (owned) {
            if (!verify_active_xovi()) {
                last_error =
                    "the broker-owned stock session lacks its verified Android menu";
                return false;
            }
            write_xovi_status("active", runtime && runtime->bundled
                ? "packaged Android return menu"
                : "owner extensions plus Android return menu");
            return true;
        }
        struct stat dropin{};
        if (::lstat(options.xovi_dropin.c_str(), &dropin) == 0 ||
            xovi_loaded || any_xovi_environment) {
            last_error = "the running stock session contains unowned XOVI state";
            return false;
        }
        last_error = "the broker-owned stock session has no verified Android return menu";
        return false;
    }

    bool cleanup_xovi_after_stop() {
        if (!cleanup_xovi_appload_launcher()) {
            // A launcher link owns no display or process lifetime. Report it,
            // then continue withdrawing the preload drop-in—the latter is the
            // safety-critical condition for allowing Android to start.
            std::cerr << "sessiond: " << last_error << " (continuing)\n";
            last_error.clear();
        }
        if (!cleanup_owned_xovi_dropin()) return false;
        ::unlink(xovi_menu_ready_marker().c_str());
        if (!cleanup_user_xovi_menu_links()) return false;
        if (!remove_upstream_xovi_overlay()) return false;
        return true;
    }

    bool stop_xovi_takeovers() {
        // AppLoad normally keeps children in xochitl.service's cgroup. Riddle
        // deliberately escapes into this transient service so it can own
        // Quill directly; stop the known owner after revoking the grant, making
        // its ExecStopPost xochitl restart harmless.
        constexpr std::array<const char*, 1> units{{"riddle-takeover.service"}};
        for (const char* unit : units) {
            if (!unit_running_or_starting(unit)) continue;
            if (systemctl({"stop", unit}) != 0 ||
                !wait_for(15, [unit] { return !unit_running_or_starting(unit); }, 250)) {
                last_error = std::string("XOVI takeover unit did not stop: ") + unit;
                return false;
            }
        }
        return true;
    }

    bool start_xochitl_and_wait() {
        systemctl({"reset-failed", "xochitl"});
        const auto restarts_before = unit_restart_count("xochitl");
        if (!restarts_before) {
            last_error = "cannot read xochitl's restart counter";
            return false;
        }
        if (systemctl({"start", "--no-block", "xochitl"}) != 0) {
            last_error = "xochitl start job was rejected";
            return false;
        }
        if (!wait_for(options.xochitl_timeout_s, [] {
                return unit_active("xochitl");
            }, 250)) {
            last_error = "xochitl did not become active";
            return false;
        }
        // A preload/extension failure can crash after systemd first declares
        // the unit active. Merely checking ActiveState again can accept a
        // replacement process in the middle of systemd's restart loop—the
        // incompatible pre-3.28 AppLoad hooks did exactly that. Pin both the
        // process identity and NRestarts throughout the probation window.
        const pid_t initial_pid = unit_main_pid("xochitl");
        if (initial_pid <= 1) {
            last_error = "xochitl became active without a main process";
            return false;
        }
        const auto start_is_stable = [&] {
            const auto restarts_now = unit_restart_count("xochitl");
            return unit_active("xochitl") &&
                   unit_main_pid("xochitl") == initial_pid && restarts_now &&
                   *restarts_now == *restarts_before;
        };
        const std::uint64_t deadline = monotonic_ns() + 3'000'000'000ULL;
        while (monotonic_ns() < deadline) {
            if (!start_is_stable()) {
                last_error = "xochitl restarted during its startup stability window";
                return false;
            }
            sleep_ms(250);
        }
        if (!start_is_stable()) {
            last_error = "xochitl restarted during its startup stability window";
            return false;
        }
        return true;
    }

    bool stop_xochitl_for_menu_retry() {
        const pid_t pid = unit_main_pid("xochitl");
        static_cast<void>(systemctl({"stop", "xochitl"}));
        if (!wait_for(30, [pid] {
                return !unit_active("xochitl") && process_gone(pid, "xochitl");
            }, 250)) {
            last_error = "XOVI xochitl did not stop before the menu-runtime retry";
            return false;
        }
        return true;
    }

    void capture_android_brightness() {
        const auto value = read_first_line(options.backlight + "/brightness");
        if (value.empty()) return;
        android_brightness = value;
        // Survives a broker restart mid-session; the return re-reads it.
        write_whole_file(session_path("android-brightness"), value + "\n");
    }

    // Restores both halves: bl_power, which xochitl's sleep switches off out
    // of band, and the level itself.
    void restore_android_brightness() {
        write_whole_file(options.backlight + "/bl_power", "0\n");
        std::string value = android_brightness;
        if (value.empty()) value = read_first_line(session_path("android-brightness"));
        if (value.empty()) return;
        if (!write_whole_file(options.backlight + "/brightness", value + "\n")) {
            std::cerr << "sessiond: could not restore the frontlight level\n";
            return;
        }
        std::cerr << "sessiond: frontlight restored to " << value << '\n';
        android_brightness.clear();
    }

    // Updater units that must not run while the stock session owns the device.
    // A stock OTA installs into the *inactive* slot, which during
    // a stock session is the Android slot, and overwrites it wholesale.
    // xochitl's AutoUpdate setting does not gate this: swupdate takes its
    // deployments from the server through suricatta, so the only thing that
    // stops it is the unit being masked.
    //
    // These are runtime masks by design - /run cannot outlive a reboot, so a
    // crashed broker never leaves the device permanently unable to update.
    static constexpr std::array<std::pair<const char*, const char*>, 4>
        stock_session_masks{{
            {"swupdate.service", "swupdate-mask-owned"},
            {"swupdate.socket", "swupdate-socket-mask-owned"},
            {"update-engine.service", "update-engine-mask-owned"},
            {"rm-apply-ota.service", "apply-ota-mask-owned"},
        }};
    static constexpr std::array<std::pair<const char*, const char*>, 2>
        legacy_stock_sleep_masks{{
            // Migration only. Current builds never acquire these masks.
            {"sleep.target", "sleep-mask-owned"},
            {"suspend.target", "suspend-mask-owned"},
        }};

    bool acquire_owned_runtime_mask(const char* unit, const char* marker_name) {
        // A pre-existing runtime mask belongs to the operator or another flow;
        // honor it without claiming ownership or later unmasking it.
        if (runtime_unit_masked(unit)) return true;
        const std::string marker = session_path(marker_name);
        if (!touch_file(marker)) return false;
        if (systemctl({"mask", "--runtime", unit}) != 0 || !runtime_unit_masked(unit)) {
            // The marker is written first so a broker crash at any later point
            // leaves enough ownership evidence for startup cleanup.
            if (runtime_unit_masked(unit))
                static_cast<void>(systemctl({"unmask", "--runtime", unit}));
            ::unlink(marker.c_str());
            return false;
        }
        return true;
    }

    bool release_owned_runtime_mask(const char* unit, const char* marker_name) const {
        const std::string marker = session_path(marker_name);
        if (::access(marker.c_str(), F_OK) != 0) return true;
        if (runtime_unit_masked(unit) &&
            (systemctl({"unmask", "--runtime", unit}) != 0 ||
             runtime_unit_masked(unit)))
            return false;
        ::unlink(marker.c_str());
        return true;
    }

    bool acquire_stock_session_masks() {
        for (std::size_t index = 0; index < stock_session_masks.size(); ++index) {
            const auto& [unit, marker] = stock_session_masks[index];
            if (acquire_owned_runtime_mask(unit, marker)) continue;
            // Unwind only what this attempt claimed, so a mask the operator
            // already owned is never released underneath them.
            for (std::size_t done = 0; done < index; ++done)
                static_cast<void>(release_owned_runtime_mask(
                    stock_session_masks[done].first,
                    stock_session_masks[done].second));
            last_error = std::string("cannot mask ") + unit +
                         " for the stock session";
            return false;
        }
        return true;
    }

    bool release_stock_session_masks() const {
        bool released = true;
        for (const auto& [unit, marker] : stock_session_masks)
            released = release_owned_runtime_mask(unit, marker) && released;
        return released;
    }

    bool release_legacy_stock_sleep_masks() const {
        bool released = true;
        for (const auto& [unit, marker] : legacy_stock_sleep_masks)
            released = release_owned_runtime_mask(unit, marker) && released;
        return released;
    }

    // Host swapping follows the session in the foreground (runtime-prepare
    // session-swap). Best effort: a failure leaves the previous policy, which
    // both sessions survive, and must never fail a switch.
    void set_session_swap(const char* session_name) const {
        const auto result = run_command(
            {options.runtime_prepare, "session-swap", session_name}, 5000);
        if (result.status != 0)
            std::cerr << "sessiond: could not apply the " << session_name
                      << " swap policy\n";
    }

    // The state file doubles as the session's presence marker for the sleep
    // hook, androidd's session.status and the lab return timer: any state
    // other than a healthy Android session keeps the test-return inhibited.
    void publish_guest_session() {
        constexpr char path[] = "/run/remarkable-android-guest/android-session";
        if (!guest_notice_loaded) {
            guest_notice = read_first_line(path);
            guest_notice_loaded = true;
        }
        const bool android_ready = machine.idle() &&
            machine.state() == session::State::android_active &&
            ::access(inhibit_path("ui-ready").c_str(), F_OK) == 0;
        bool ready = android_ready;
        if (!android_ready) {
            guest_settle.reset();
        } else if (!session::active_guest_session_notice(guest_notice)) {
            // Only a new session waits; a broker restart keeps the current one.
            const std::uint64_t now_ms = monotonic_ns() / 1'000'000ULL;
            const std::uint64_t waited_ms = guest_settle.waited_ms(now_ms);
            ready = guest_settle.settled(
                session::parse_cpu_sample(read_first_line("/proc/stat")), now_ms);
            if (ready)
                std::cerr << "sessiond: guest session published after "
                          << waited_ms << " ms "
                          << (guest_settle.settled_by_idle()
                                  ? "(CPU settled)\n"
                                  : "(settle wait ended without an idle window)\n");
        }
        const auto next = session::guest_session_notice(ready, guest_notice,
            ready && !session::active_guest_session_notice(guest_notice)
                ? read_first_line("/proc/sys/kernel/random/uuid") : "");
        if (next == guest_notice) return;
        if (write_atomic_file(path, next + "\n")) {
            guest_notice = next;
            guest_notice_error = false;
        } else {
            // This advisory UI notice must never fail a session switch. Retry
            // on the next broker tick, without flooding the system journal.
            if (!guest_notice_error)
                std::cerr << "sessiond: could not publish guest session notice\n";
            guest_notice_error = true;
            // Invalidate in memory even if an inactive write failed, so a
            // subsequent return cannot accidentally reuse the old generation.
            if (!ready) guest_notice.clear();
        }
    }

    void write_state() {
        const char* name = session::state_name(machine.state());
        std::string content{name};
        content.push_back('\n');
        if (!last_error.empty()) {
            content.append(last_error);
            content.push_back('\n');
        }
        const std::string temporary = options.state_file + ".tmp";
        if (write_whole_file(temporary, content) &&
            ::rename(temporary.c_str(), options.state_file.c_str()) == 0)
            published_state = machine.state();
        ensure_inhibit_dir();
        const std::string test_return = inhibit_path("inhibit-test-return");
        if (machine.state() == session::State::android_active)
            ::unlink(test_return.c_str());
        else
            touch_file(test_return);
        publish_guest_session();
    }

    void publish_state_change() {
        if (!published_state || *published_state != machine.state()) write_state();
    }

    bool wait_for(unsigned timeout_s, const std::function<bool()>& done,
                  unsigned poll_interval_ms = 500) const {
        const std::uint64_t deadline =
            monotonic_ns() + static_cast<std::uint64_t>(timeout_s) * 1'000'000'000ULL;
        while (monotonic_ns() < deadline) {
            if (done()) return true;
            sleep_ms(poll_interval_ms);
        }
        return done();
    }

    bool set_android_usb_mtp(bool enabled) {
        sockaddr_un address{};
        if (options.usb_control_socket.size() >= sizeof(address.sun_path)) {
            last_error = "USB broker socket path is too long";
            return false;
        }
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            last_error = std::string("cannot open USB broker socket: ") +
                         std::strerror(errno);
            return false;
        }
        timeval timeout{2, 0};
        static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                       sizeof(timeout)));
        static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                                       sizeof(timeout)));
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, options.usb_control_socket.c_str(),
                     sizeof(address.sun_path) - 1);
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
            const int saved = errno;
            ::close(fd);
            last_error = std::string("cannot connect to USB broker: ") +
                         std::strerror(saved);
            return false;
        }
        const std::string request =
            std::string("{\"jsonrpc\":\"2.0\",\"id\":1,"
                        "\"method\":\"usb.setFunctions\",\"params\":{\"mtp\":") +
            (enabled ? "1" : "0") + "}}\n";
        std::size_t sent{};
        while (sent < request.size()) {
            const auto count = ::send(fd, request.data() + sent, request.size() - sent,
                                      MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            sent += static_cast<std::size_t>(count);
        }
        std::array<char, 1024> reply{};
        const auto received = sent == request.size()
                                  ? ::recv(fd, reply.data(), reply.size() - 1, 0)
                                  : -1;
        const int saved = errno;
        ::close(fd);
        if (received <= 0) {
            last_error = std::string("USB broker did not answer: ") +
                         std::strerror(saved);
            return false;
        }
        const std::string_view response(reply.data(), static_cast<std::size_t>(received));
        const std::string expected = std::string("\"mtp\":") +
                                     (enabled ? "true" : "false");
        if (response.find("\"result\"") == std::string_view::npos ||
            response.find(expected) == std::string_view::npos) {
            last_error = std::string("USB broker rejected the MTP ") +
                         (enabled ? "restore" : "disarm");
            return false;
        }
        return true;
    }

    bool restore_android_usb() {
        if (::access(options.usb_restore_marker.c_str(), F_OK) != 0) return true;
        return set_android_usb_mtp(true);
    }

    bool execute(session::Action action) {
        using session::Action;
        last_error.clear();
        switch (action) {
            case Action::acquire_wake_lock: {
                kernel_wake_lock(true);
                ensure_inhibit_dir();
                touch_file(inhibit_path("inhibit-suspend"));
                return true;
            }
            case Action::release_wake_lock: {
                ::unlink(inhibit_path("inhibit-suspend").c_str());
                kernel_wake_lock(false);
                return true;
            }
            case Action::stop_android_stack: {
                capture_android_brightness();
                systemctl({"reset-failed", "rm-android-container", "rm-inkd",
                           "rm-android-displayd"});
                const pid_t displayd_pid = unit_main_pid("rm-android-displayd");
                systemctl({"stop", "rm-android-container", "rm-inkd",
                           "rm-android-displayd"});
                const bool stopped = wait_for(options.stop_timeout_s, [] {
                    return !unit_active("rm-android-container") &&
                           !unit_active("rm-inkd") &&
                           !unit_active("rm-android-displayd");
                }, 250);
                if (!stopped) {
                    last_error = "android stack did not stop";
                    return false;
                }
                // Process exit is the only proof the panel was released; the
                // display daemon's PrivateTmp hides the Quill lock file.
                const bool exited = wait_for(10, [displayd_pid] {
                    return process_gone(displayd_pid, "rm-android-displayd");
                });
                if (!exited) last_error = "display daemon process survived its unit";
                return exited;
            }
            case Action::start_android_stack: {
                // A cold recovery can meet a container this daemon (or a
                // previous instance) froze. runc exec never returns against a
                // frozen guest, so thaw first and let the cold plan proceed;
                // the container unit is already active in that case.
                if (container_status(options) == "paused" || unified_freeze_pending(options)) {
                    std::cerr << "sessiond: thawing a frozen guest before the cold path\n";
                    release_guest_freeze(options);
                    frozen_since_ns = 0;
                    // A thawed guest keeps the screen-off state it froze with,
                    // and nothing else on the cold path wakes it. Without this,
                    // the sleep coordinator reads a screen-off lease and
                    // quiesces the freshly started bridges, stranding the panel
                    // on the handoff frame (the failure a non-powerd return,
                    // e.g. the AppLoad "Switch to Android" app, hits). Mirror
                    // resume_guest's wake so every return path lands screen-on.
                    run_command({options.runc, "exec", options.container,
                                 "/system/bin/input", "keyevent", "224"}, 10000);
                }
                systemctl({"reset-failed", "rm-android-displayd", "rm-androidd",
                           "rm-inkd", "rm-android-container"});
                if (systemctl({"start", "--no-block", "rm-android-container"}) != 0) {
                    last_error = "container start was rejected";
                    return false;
                }
                android_start_queued_ns = monotonic_ns();
                return true;
            }
            case Action::wait_android_stack: {
                if (!wait_for(30, [] { return unit_active("rm-android-container"); }, 250)) {
                    last_error = "container unit did not become active";
                    return false;
                }
                const bool booted = wait_for(options.boot_timeout_s, [this] {
                    const auto result = run_command({options.runc, "exec",
                                                     options.container,
                                                     "/system/bin/getprop",
                                                     "sys.boot_completed"});
                    return result.status == 0 &&
                           result.output.find('1') != std::string::npos;
                }, 250);
                if (!booted) {
                    last_error = "Android did not report boot_completed";
                    return false;
                }
                // The container start recreated /run/remarkable-android and
                // orphaned the control broker's socket; restart it last.
                // ignore-dependencies is load-bearing: the container
                // Requires= the broker, so a plain restart propagates a
                // container bounce - observed killing the boot acknowledger
                // mid-activation and leaving the slot counter uncleared.
                systemctl({"restart", "--job-mode=ignore-dependencies",
                           "rm-androidd"});
                restore_android_brightness();
                if (android_start_queued_ns != 0) {
                    std::cerr << "sessiond: Android stack ready elapsed_ms="
                              << (monotonic_ns() - android_start_queued_ns) / 1'000'000ULL
                              << '\n';
                    android_start_queued_ns = 0;
                }
                return true;
            }
            case Action::arm_transition_frame: {
                // Only a flag: the display daemon paints it from the Quill
                // session it already owns (on stop) or is about to open
                // anyway (on start). Running a second Quill process here cost
                // 4.9 s per leg and put a second owner on the panel, which is
                // exactly what the handoff sequencing exists to prevent.
                if (!touch_file(session_path("switching-frame"))) {
                    last_error = "cannot arm the transition frame";
                    return false;
                }
                return true;
            }
            case Action::disarm_android_usb:
                return set_android_usb_mtp(false);
            case Action::restore_android_usb:
                return restore_android_usb();
            case Action::stop_bt_bridge_start_bluez: {
                systemctl({"stop", "rm-android-btd"});
                return systemctl({"start", "bluetooth"}) == 0;
            }
            case Action::stop_bluez_start_bt_bridge: {
                systemctl({"stop", "bluetooth"});
                return systemctl({"start", "rm-android-btd"}) == 0;
            }
            case Action::start_host_wifi: {
                const std::string phy_path = "/sys/class/ieee80211/" + options.phy;
                (void)wait_for(10, [&phy_path] {
                    return ::access(phy_path.c_str(), F_OK) == 0;
                });
                // restart, not start: a supplicant that stayed active across
                // the phy handoff holds a stale association and xochitl's
                // Wi-Fi looks dead until it is toggled; a fresh instance
                // associates on its own.
                return systemctl({"restart", host_wifi_unit()}) == 0;
            }
            case Action::stop_host_wifi: {
                return systemctl({"stop", host_wifi_unit()}) == 0;
            }
            case Action::grant_xochitl: {
                ::unlink("/tmp/epframebuffer.lock");
                const XoviPreparation xovi = prepare_xovi();
                if (xovi.fatal) {
                    last_error = xovi.detail;
                    write_xovi_status("error", last_error);
                    return false;
                }
                if (!touch_file(options.flag_file)) {
                    last_error = "cannot grant the xochitl start condition";
                    return false;
                }
                const bool started = start_xochitl_and_wait();
                const bool verified = started &&
                    wait_for(std::min(options.xochitl_timeout_s, 30U), [this] {
                        return verify_active_xovi();
                    }, 250);
                if (verified) {
                    write_xovi_status("active", xovi.detail);
                    std::cerr << "sessiond: verified Android menu active in the "
                                 "broker-owned stock session\n";
                    return true;
                }

                const std::string xovi_failure = started
                    ? "XOVI started without constructing the Android return menu"
                    : last_error;
                std::cerr << "sessiond: " << xovi_failure
                          << (xovi.bundled
                                  ? "; rejecting the stock session\n"
                                  : "; retrying with the packaged menu runtime\n");
                // Revoke the start grant first. A full-screen AppLoad app may
                // have escaped into riddle-takeover.service; its stop hook
                // tries to start xochitl, and the missing grant makes that
                // restart harmless while we quiesce every known panel owner.
                ::unlink(options.flag_file.c_str());
                if (!stop_xovi_takeovers() || !stop_xochitl_for_menu_retry() ||
                    !cleanup_xovi_after_stop()) {
                    ::unlink(options.flag_file.c_str());
                    return false;
                }
                if (xovi.bundled) {
                    last_error = xovi_failure;
                    write_xovi_status("error", last_error);
                    return false;
                }

                const XoviPreparation recovery = prepare_xovi(true);
                if (recovery.fatal) {
                    last_error = recovery.detail;
                    write_xovi_status("error", last_error);
                    return false;
                }
                if (!touch_file(options.flag_file)) {
                    last_error =
                        "cannot restore the xochitl grant for the menu recovery";
                    return false;
                }
                const bool recovery_started = start_xochitl_and_wait();
                const bool recovery_verified = recovery_started &&
                    wait_for(std::min(options.xochitl_timeout_s, 30U), [this] {
                        return verify_active_xovi();
                    }, 250);
                if (!recovery_verified) {
                    const std::string recovery_failure = recovery_started
                        ? "the packaged Android return menu did not instantiate"
                        : last_error;
                    ::unlink(options.flag_file.c_str());
                    static_cast<void>(stop_xovi_takeovers());
                    static_cast<void>(stop_xochitl_for_menu_retry());
                    static_cast<void>(cleanup_xovi_after_stop());
                    last_error = recovery_failure;
                    write_xovi_status("error", last_error);
                    return false;
                }
                write_xovi_status("active", recovery.detail);
                last_error.clear();
                return true;
            }
            case Action::revoke_xochitl: {
                const pid_t xochitl_pid = unit_main_pid("xochitl");
                const bool was_running = xochitl_pid > 1 || unit_active("xochitl");
                // The vendor table is device-specific. Discover the one held or
                // cached by the outgoing xochitl and read it while sync/stop do
                // their own work, then reap the reader before displayd can start.
                const pid_t readahead_pid =
                    spawn_waveform_readahead(xochitl_pid, options.waveform_dir);
                // Flush notebook and service state before asking xochitl to
                // leave. The unit Result below distinguishes a clean stop from
                // a timeout/forced kill even when the process is eventually gone.
                ::sync();
                ::unlink(options.flag_file.c_str());
                const bool takeovers_stopped = stop_xovi_takeovers();
                const std::string takeover_error = last_error;
                const int stop_result = systemctl({"stop", "xochitl"});
                const bool stopped = wait_for(30, [xochitl_pid] {
                    return !unit_active("xochitl") &&
                           process_gone(xochitl_pid, "xochitl");
                }, 250);
                const bool readahead_ok = wait_readahead(readahead_pid, 5000);
                if (readahead_pid > 0 && !readahead_ok)
                    std::cerr << "sessiond: waveform readahead failed (continuing)\n";
                if (!stopped) {
                    // A live owner may still be inside a panel operation. Keep
                    // its lock and fail closed; recovery must not start displayd.
                    last_error = "xochitl did not stop";
                    return false;
                }
                if (!takeovers_stopped) {
                    last_error = takeover_error;
                    return false;
                }
                ::unlink("/tmp/epframebuffer.lock");
                // The process and every normal AppLoad child are gone before
                // its preload environment is withdrawn. Also undo the exact
                // tmpfs overlay created by an accidental upstream xovi/start;
                // never let Android run while that overlay hides the gate.
                if (!cleanup_xovi_after_stop()) return false;
                if (stop_result != 0) {
                    last_error = "xochitl stop job failed";
                    return false;
                }
                if (was_running) {
                    const auto result = unit_property("xochitl", "Result");
                    if (!result || *result != "success") {
                        last_error = "xochitl exited without a clean service result";
                        return false;
                    }
                }
                return true;
            }
            case Action::grab_power_key: {
                // Xochitl must retain its normal suspend path while it owns the
                // panel. Clear any stale protection found there,
                // then keep only the runtime OTA masks and exclusive power-key
                // routing that this broker still owns.
                kernel_wake_lock_named(legacy_stock_session_lock, false);
                if (!release_legacy_stock_sleep_masks()) {
                    last_error = "cannot release legacy stock sleep masks";
                    return false;
                }
                if (!acquire_stock_session_masks()) {
                    return false;
                }
                ensure_inhibit_dir();
                if (!touch_file(inhibit_path("inhibit-powerkey"))) {
                    static_cast<void>(release_stock_session_masks());
                    last_error = "cannot inhibit the Android power broker";
                    return false;
                }
                if (!power_key.acquire(options)) {
                    ::unlink(inhibit_path("inhibit-powerkey").c_str());
                    static_cast<void>(release_stock_session_masks());
                    last_error = "cannot exclusively own and replay the stock power key";
                    return false;
                }
                return true;
            }
            case Action::quiesce_guest: {
                // Before anything else: the screen-off below makes Android
                // drive the frontlight to zero, so sampling after it would
                // capture darkness and restore darkness on the way back.
                capture_android_brightness();
                // Best effort by design: a guest that cannot answer is frozen
                // regardless. Each call is bounded so an unresponsive framework
                // cannot stretch the ownerless window.
                for (const char* service : {"wifi", "bluetooth"})
                    run_command({options.runc, "exec", options.container,
                                 "/system/bin/svc", service, "disable"}, 6000);
                run_command({options.runc, "exec", options.container,
                             "/system/bin/input", "keyevent", "26"}, 6000);
                // Let SurfaceFlinger settle so the freeze point is not in the
                // middle of a present.
                sleep_ms(400);
                // The screen-off above reaches SystemUI and the apps as a
                // SCREEN_OFF broadcast. ActivityManager times every delivery
                // against uptime, which keeps running while the guest is
                // frozen, so a delivery still pending at the freeze point is
                // reported as "not responding" the moment the guest thaws,
                // with the whole stock session counted as its delay. Let the
                // broadcast queues drain before freezing. Bounded inside the
                // guest too, so a queue that cannot drain (a busy first boot)
                // costs these seconds and leaves no process behind.
                run_command({options.runc, "exec", options.container,
                             "/system/bin/toybox", "timeout", "-k", "1", "6",
                             "/system/bin/cmd", "activity", "wait-for-broadcast-idle"},
                            8000);
                ::sync();
                return true;
            }
            case Action::freeze_guest: {
                const FreezerProbe probe = freezer_probe(options);
                if (probe.path.empty()) {
                    last_error = "freezer controller is unavailable";
                    return false;
                }
                if (run_command({options.runc, "pause", options.container}, 15000).status != 0) {
                    // A rejected pause can still have asked the kernel to
                    // freeze (unified layout, timed-out wait). Never leave
                    // the guest in that state behind a failed handoff.
                    release_guest_freeze(options);
                    last_error = "runc pause was rejected";
                    return false;
                }
                // runc reporting success is not proof: verify both its own view
                // and the kernel's before anything else touches the panel.
                const bool frozen = wait_for(10, [&] {
                    return container_status(options) == "paused" &&
                           kernel_confirms_freezer(probe, true);
                }, 200);
                if (!frozen) {
                    release_guest_freeze(options);
                    last_error = "container did not reach FROZEN";
                    return false;
                }
                frozen_since_ns = monotonic_ns();
                std::cerr << "sessiond: guest frozen (" << probe.path << ")\n";
                // The stock session runs with stock's own swap policy.
                set_session_swap("stock");
                return true;
            }
            case Action::thaw_guest: {
                if (run_command({options.runc, "resume", options.container}, 15000).status != 0 &&
                    !withdraw_unified_freeze(options)) {
                    last_error = "runc resume was rejected";
                    return false;
                }
                const FreezerProbe probe = freezer_probe(options);
                const bool running_now = wait_for(10, [&] {
                    return container_status(options) == "running" &&
                           (probe.path.empty() || kernel_confirms_freezer(probe, false));
                }, 200);
                if (!running_now) {
                    last_error = "container did not resume";
                    return false;
                }
                const auto frozen_ms = frozen_since_ns == 0
                                           ? 0
                                           : (monotonic_ns() - frozen_since_ns) / 1'000'000ULL;
                frozen_since_ns = 0;
                std::cerr << "sessiond: guest thawed after " << frozen_ms << " ms frozen\n";
                set_session_swap("android");
                return true;
            }
            case Action::move_phy_to_host: {
                // A frozen container's netns never tears down, so the kernel
                // never hands the radio back on its own.
                run_command({options.host_ip, "netns", "exec", "rm-android",
                             "/usr/sbin/iw", "phy", options.phy, "set", "netns", "1"}, 15000);
                const std::string phy_path = "/sys/class/ieee80211/" + options.phy;
                if (!wait_for(10, [&phy_path] {
                        return ::access(phy_path.c_str(), F_OK) == 0;
                    }, 250)) {
                    last_error = "Wi-Fi phy did not return to the host";
                    return false;
                }
                return true;
            }
            case Action::move_phy_to_guest: {
                // Kick the dedicated handoff service, which finds the container
                // pid, moves the phy into its netns and raises the link. It
                // runs and retries on its own (and is Requires=/Wants=-coupled
                // to the container for cold switches and restarts), so fire it
                // without blocking the switch on the radio: a warm return must
                // stay fast, and Wi-Fi is a best-effort post-step that must
                // never fail the switch.
                static_cast<void>(systemctl(
                    {"restart", "--no-block", "rm-android-wifi-handoff.service"}));
                return true;
            }
            case Action::stop_display_bridges: {
                // Only if quiesce_guest did not already sample a live screen:
                // a recovery sweep can reach here without it.
                if (android_brightness.empty()) capture_android_brightness();
                systemctl({"reset-failed", "rm-inkd", "rm-android-displayd"});
                const pid_t displayd_pid = unit_main_pid("rm-android-displayd");
                // ignore-dependencies keeps this stop from propagating into the
                // frozen container. The shipped container unit only Wants= the
                // bridges, but the warm path must not depend on that being true
                // of whatever unit generation is installed: a propagated stop
                // here would destroy exactly the state the warm tier exists to
                // preserve.
                systemctl({"stop", "--job-mode=ignore-dependencies",
                           "rm-inkd", "rm-android-displayd"});
                const bool stopped = wait_for(options.stop_timeout_s, [] {
                    return !unit_active("rm-inkd") && !unit_active("rm-android-displayd");
                }, 250);
                if (!stopped) {
                    last_error = "display bridges did not stop";
                    return false;
                }
                const bool exited = wait_for(10, [displayd_pid] {
                    return process_gone(displayd_pid, "rm-android-displayd");
                });
                if (!exited) last_error = "display daemon process survived its unit";
                return exited;
            }
            case Action::start_display_bridges: {
                systemctl({"reset-failed", "rm-android-displayd", "rm-inkd"});
                if (systemctl({"start", "rm-android-displayd"}) != 0) {
                    last_error = "display bridge start was rejected";
                    return false;
                }
                if (!wait_for(30, [] { return unit_active("rm-android-displayd"); }, 250)) {
                    last_error = "display bridge did not become active";
                    return false;
                }
                systemctl({"start", "--no-block", "rm-inkd"});
                restore_android_brightness();
                return true;
            }
            case Action::resume_guest: {
                for (const char* service : {"wifi", "bluetooth"})
                    run_command({options.runc, "exec", options.container,
                                 "/system/bin/svc", service, "enable"}, 10000);
                run_command({options.runc, "exec", options.container,
                             "/system/bin/input", "keyevent", "224"}, 10000);
                // The panel currently holds the handoff frame; the guest's
                // composition is unchanged, so ask for one full repaint.
                const auto pid_text = read_first_line("/run/remarkable-android/displayd.pid");
                if (!pid_text.empty()) {
                    const auto pid = static_cast<pid_t>(std::strtol(pid_text.c_str(), nullptr, 10));
                    if (pid > 1) ::kill(pid, SIGUSR1);
                }
                // The wake event above makes Android re-drive the frontlight
                // from its own state, which is the value it had when it went
                // to sleep - zero. Re-apply the captured level last so the
                // panel comes back lit without touching the slider.
                restore_android_brightness();
                return true;
            }
            case Action::release_power_key: {
                power_key.release(options);
                ::unlink(inhibit_path("inhibit-powerkey").c_str());
                // Attempt both cleanup sets even if one unit fails. In
                // particular, an unrelated updater-mask failure must never
                // leave a legacy sleep/suspend mask behind and recreate the
                // stock self-wake loop we are migrating away from.
                const bool current_masks_released = release_stock_session_masks();
                const bool legacy_masks_released = release_legacy_stock_sleep_masks();
                const bool masks_released =
                    current_masks_released && legacy_masks_released;
                kernel_wake_lock_named(legacy_stock_session_lock, false);
                if (!masks_released)
                    last_error = "cannot release session-owned runtime masks";
                return masks_released;
            }
        }
        return false;
    }

    void run_plan() {
        publish_state_change();
        while (const auto action = machine.next()) {
            const auto action_started = monotonic_ns();
            const bool ok = execute(*action);
            std::cerr << "sessiond: action=" << session::action_name(*action)
                      << " result=" << (ok ? "success" : "failure")
                      << " elapsed_ms=" << (monotonic_ns() - action_started) / 1'000'000ULL
                      << '\n';
            if (!ok)
                std::cerr << "sessiond: " << session::action_name(*action)
                          << " failed: " << last_error << '\n';
            const std::string failure = last_error;
            machine.complete(ok, monotonic_ns());
            if (!ok) last_error = failure;
            publish_state_change();
        }
        if (machine.state() == session::State::stock_active && published_state &&
            *published_state == session::State::stock_active) {
            systemctl({"reset-failed", options.runtime_stage_unit});
            if (systemctl({"start", "--no-block", options.runtime_stage_unit}) == 0)
                std::cerr << "sessiond: detached Android runtime staging queued\n";
            else
                std::cerr << "sessiond: could not start detached Android runtime staging\n";
        }
    }

    void repair_idle_android_transition_guard() {
        // inhibit-suspend and rm-session-switch are transaction-owned. A
        // daemon that survives a failed/aborted plan can otherwise leave the
        // marker behind indefinitely even after the state machine converged
        // to idle Android, silently preventing panel standby. Never touch it
        // while a plan or stock session is active.
        if (!machine.idle() || machine.state() != session::State::android_active)
            return;
        const std::string path = inhibit_path("inhibit-suspend");
        if (::unlink(path.c_str()) == 0) {
            kernel_wake_lock(false);
            std::cerr << "sessiond: repaired stale idle Android suspend inhibit\n";
        } else if (errno != ENOENT) {
            std::cerr << "sessiond: cannot repair stale suspend inhibit: "
                      << std::strerror(errno) << '\n';
        }
    }

    // Every normal same-slot handoff requests warm. This is deliberately not
    // a user preference: the safety preconditions below downgrade an
    // individual handoff to cold whenever retained Android state is unsafe.
    session::SwitchTier resolve_tier(session::Session target) const {
        constexpr auto preferred = session::SwitchTier::warm;
        session::WarmPreconditions preconditions;
        preconditions.freezer_available = !freezer_probe(options).path.empty();
        const auto status = container_status(options);
        preconditions.container_running =
            target == session::Session::stock_session ? status == "running"
                                                      : status == "paused";
        preconditions.freeze_within_limit =
            target == session::Session::stock_session || frozen_since_ns == 0 ||
            (monotonic_ns() - frozen_since_ns) <
                static_cast<std::uint64_t>(options.warm_max_freeze_s) * 1'000'000'000ULL;
        const auto effective = session::effective_tier(preferred, preconditions);
        if (effective != preferred)
            std::cerr << "sessiond: warm switch unavailable (freezer="
                      << preconditions.freezer_available
                      << " container=" << status
                      << " withinLimit=" << preconditions.freeze_within_limit
                      << "); using cold\n";
        return effective;
    }

    void submit(session::Session target) {
        const auto tier = resolve_tier(target);
        std::cerr << "sessiond: switch requested target="
                  << (target == session::Session::stock_session ? "stock" : "android")
                  << " tier=" << session::tier_name(tier) << '\n';
        const auto result = machine.request(target, tier, monotonic_ns());
        switch (result) {
            case session::RequestResult::accepted:
                last_error.clear();
                run_plan();
                break;
            case session::RequestResult::busy:
                break;
            case session::RequestResult::already_active:
                break;
            case session::RequestResult::cooling_down:
                last_error = "switch refused: cooling down";
                write_state();
                std::cerr << "sessiond: switch refused, cooling down\n";
                break;
        }
    }

    void consume_request_file() {
        const int fd = ::open(options.request_file.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        std::array<char, 64> buffer{};
        const auto count = ::read(fd, buffer.data(), buffer.size() - 1);
        ::close(fd);
        ::unlink(options.request_file.c_str());
        if (count <= 0) return;
        const auto target =
            session::parse_request({buffer.data(), static_cast<std::size_t>(count)});
        if (!target) {
            std::cerr << "sessiond: ignoring malformed session request\n";
            return;
        }
        submit(*target);
    }

    void poll_power_key() {
        if (power_key.event_fd < 0) {
            sleep_ms(500);
            return;
        }
        pollfd descriptor{power_key.event_fd, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, 500);
        if (ready <= 0) return;
        if ((descriptor.revents & (POLLERR | POLLHUP)) != 0) {
            power_key.release(options);
            return;
        }
        struct input_event event{};
        while (::read(power_key.event_fd, &event, sizeof(event)) ==
               static_cast<ssize_t>(sizeof(event))) {
            if (event.type != EV_KEY || event.code != KEY_POWER) continue;
            const std::uint64_t stamp_us =
                static_cast<std::uint64_t>(event.input_event_sec) * 1'000'000ULL +
                static_cast<std::uint64_t>(event.input_event_usec);
            if (event.value == 1) {
                power_key.pressed_at_us = stamp_us;
                power_key.key_down = true;
            } else if (event.value == 0 && power_key.key_down) {
                power_key.key_down = false;
                const std::uint64_t held = stamp_us >= power_key.pressed_at_us
                                               ? (stamp_us - power_key.pressed_at_us) / 1000ULL
                                               : 0;
                const bool held_long =
                    session::is_long_press(held, options.long_press_ms);
                const bool double_tap = session::is_double_short_press(
                    power_key.previous_was_short, power_key.last_release_us,
                    !held_long, stamp_us, options.double_tap_ms);
                if (held_long || double_tap) {
                    power_key.last_release_us = 0;
                    power_key.previous_was_short = false;
                } else {
                    power_key.last_release_us = stamp_us;
                    power_key.previous_was_short = true;
                }
                // Attended gates need to see how a human press classified;
                // one line per release is cheap and lives in the journal.
                std::cerr << "sessiond: power key held " << held << " ms"
                          << (double_tap ? ", double tap" : "") << " -> "
                          << (held_long || double_tap ? "switch to Android"
                                                      : "replay to xochitl")
                          << '\n';
                if (held_long || double_tap) {
                    submit(session::Session::android_session);
                    return; // the plan released the key; the fd is gone
                }
                power_key.replay_short_press();
            }
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-android-sessiond [--request-file PATH] [--state-file PATH]"
                     " [--flag-file PATH] [--power DEV] [--runc PATH] [--container NAME]"
                     " [--runtime-prepare PATH]"
                     " [--usb-control-socket PATH] [--usb-restore-marker PATH]"
                     " [--xovi-preference PATH] [--xovi-library PATH]"
                     " [--xovi-service-root PATH] [--xovi-dropin PATH] [--xovi-guard PATH]"
                     " [--bundled-xovi-library PATH] [--bundled-xovi-service-root PATH]"
                     " [--bundled-xovi-bridge PATH] [--bundled-xovi-menu-patch PATH]"
                     " [--xovi-overlay-cleanup-unit UNIT]"
                     " [--xovi-appload-directory PATH] [--xovi-appload-launcher PATH]"
                     " [--phy NAME] [--runtime-stage-unit UNIT] [--splash PATH]"
                     " [--waveform-dir PATH] [--long-press-ms N] [--cooldown-s N]"
                     " [--reconcile-grace-s N]"
                     " [--stop-timeout-s N] [--xochitl-timeout-s N] [--boot-timeout-s N]"
                     " [--splash-timeout-ms N]"
                     " [--no-grab]\n";
        return 2;
    }
    std::signal(SIGINT, stop_signal);
    std::signal(SIGTERM, stop_signal);

    // Adopt whatever is actually running. A daemon restart must never disturb
    // a healthy session in either direction. An incomplete/no-owner Android
    // observation can be a systemd transaction between its component states,
    // so give it a bounded chance to settle before starting recovery (the lack
    // of this grace once bounced a container during a healthy boot).
    session::Observed observed = observe_sessions();
    if (!observed.xochitl_active &&
        !(observed.container_active && observed.displayd_active)) {
        const std::uint64_t deadline =
            monotonic_ns() + static_cast<std::uint64_t>(options.reconcile_grace_s) *
                                 1'000'000'000ULL;
        std::cerr << "sessiond: incomplete Android stack observed; waiting up to "
                  << options.reconcile_grace_s << " s before recovery\n";
        while (running && monotonic_ns() < deadline) {
            sleep_ms(500);
            observed = observe_sessions();
            if (observed.xochitl_active ||
                (observed.container_active && observed.displayd_active))
                break;
        }
    }
    if (!running) return 0;
    const auto reconciled = session::reconcile(observed);
    Broker broker{options, reconciled.state};

    // A previous instance may have died mid-transition: drop anything it
    // could still be holding before adopting the reconciled state.
    kernel_wake_lock(false);
    kernel_wake_lock_named(legacy_stock_session_lock, false);
    if (!broker.release_legacy_stock_sleep_masks())
        std::cerr << "sessiond: cannot release legacy stock sleep masks\n";
    ::unlink(broker.inhibit_path("inhibit-suspend").c_str());
    if (reconciled.state == session::State::stock_active) {
        // Re-enter the stock session's accoutrements after a daemon restart.
        const bool stock_protected = broker.execute(session::Action::grab_power_key);
        const bool xovi_safe = stock_protected && broker.stock_xovi_state_safe();
        if (!stock_protected || !xovi_safe) {
            std::cerr << "sessiond: cannot safely adopt the stock session: "
                      << broker.last_error << '\n';
            // Do not leave a live xochitl exposed to the physical suspend key.
            // The ordinary critical to-Android plan stops it (and any XOVI
            // takeover) before releasing whatever protections were recovered.
            broker.write_state();
            broker.submit(session::Session::android_session);
        }
    } else if (reconciled.state == session::State::android_active) {
        // A broker crash after Android came back but before release can leave
        // session-owned runtime masks live indefinitely. Only masks carrying
        // our ownership markers are removed here.
        if (!broker.execute(session::Action::release_power_key))
            std::cerr << "sessiond: stale stock protection cleanup failed: "
                      << broker.last_error << '\n';
        ::unlink(options.flag_file.c_str());
        if (!broker.cleanup_xovi_after_stop()) {
            std::cerr << "sessiond: stale XOVI cleanup failed: "
                      << broker.last_error << '\n';
            broker.write_xovi_status("error", broker.last_error);
        } else if (const std::string previous =
                       read_first_line(broker.session_path("xovi-status"));
                   previous.empty() || previous == "staged") {
            broker.write_xovi_status("inactive");
        }
    }
    broker.write_state();
    if (reconciled.recover_to_android &&
        broker.machine.begin_recovery_to_android(monotonic_ns()))
        broker.run_plan();

    while (running) {
        broker.poll_power_key();
        broker.consume_request_file();
        broker.machine.on_retry_due(monotonic_ns());
        if (!broker.machine.idle()) broker.run_plan();
        broker.repair_idle_android_transition_guard();
        broker.publish_guest_session();
    }

    broker.power_key.release(options);
    return 0;
}
