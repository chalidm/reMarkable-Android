// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/input.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "rm_android/session_logic.hpp"
#include "rm_android/sleep_protocol.hpp"

// Power-button broker for the Android host (docs/DUAL_BOOT.md power section).
// The stock logind ignores the power key and the key is not mapped into the
// container, so Android never sees it. This daemon reads the SNVS power key
// on the host and drives:
//   short press -> inject KEYCODE_POWER into the guest; Android's
//                  short-press-power = go-to-sleep policy sleeps when awake
//                  and the key wakes when asleep, so it is a sleep/wake toggle
//   long press  -> launch the dual-boot-aware power menu activity in the guest
//                  (Sleep / Power off / Restart to reMarkable / Cancel), which
//                  calls back to the host power RPCs. This avoids Android's
//                  timing-based long-press-power path, which an injected key
//                  event does not reproduce reliably, and gives a menu that
//                  knows about the stock slot.
// It owns nothing panel-related; the sleep coordinator owns the wake lock.

namespace {
std::sig_atomic_t volatile running = 1;
void stop(int) { running = 0; }

struct Options {
    std::string power_device{"/dev/input/event0"};
    std::string runc{"/usr/bin/runc"};
    std::string container{"rm-android"};
    std::string inhibit{"/run/remarkable-android/inhibit-powerkey"};
    std::string power_menu{"com.remarkable.android/.PowerMenuActivity"};
    std::string session_request{"/run/rm-session/request"};
    std::string sleep_control{"/run/remarkable-android-guest/sleep-control.sock"};
    unsigned long_press_ms{600};
    unsigned double_tap_ms{600};
};

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto value = [&](std::string& target) {
            if (++i >= argc) return false;
            target = argv[i];
            return true;
        };
        if (argument == "--power") { if (!value(options.power_device)) return false; }
        else if (argument == "--runc") { if (!value(options.runc)) return false; }
        else if (argument == "--container") { if (!value(options.container)) return false; }
        else if (argument == "--inhibit") { if (!value(options.inhibit)) return false; }
        else if (argument == "--power-menu") { if (!value(options.power_menu)) return false; }
        else if (argument == "--session-request") { if (!value(options.session_request)) return false; }
        else if (argument == "--sleep-control") { if (!value(options.sleep_control)) return false; }
        else if (argument == "--long-press-ms" || argument == "--double-tap-ms") {
            const bool long_press = argument == "--long-press-ms";
            if (++i >= argc) return false;
            char* end{};
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0' || parsed == 0 || parsed > 5000) return false;
            if (long_press) options.long_press_ms = parsed;
            else options.double_tap_ms = parsed;
        } else return false;
    }
    return true;
}

bool notify_wake_edge(const Options& options) {
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (options.sleep_control.size() >= sizeof(address.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(address.sun_path, options.sleep_control.c_str(),
                options.sleep_control.size() + 1);
    const auto message = rm::android::sleep::wake_message();
    const auto sent = ::sendto(fd, message.data(), message.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    ::close(fd);
    return sent == static_cast<ssize_t>(message.size());
}

void run_detached(const std::vector<std::string>& arguments) {
    const pid_t child = ::fork();
    if (child < 0) return;
    if (child == 0) {
        // Double-fork so the injector never becomes a zombie we must reap on
        // the hot path; the key handler stays responsive.
        const pid_t grandchild = ::fork();
        if (grandchild == 0) {
            const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0) {
                ::dup2(null_fd, STDIN_FILENO);
                ::dup2(null_fd, STDOUT_FILENO);
                ::dup2(null_fd, STDERR_FILENO);
            }
            std::vector<char*> argv;
            argv.reserve(arguments.size() + 1);
            for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            ::execv(argv[0], argv.data());
            _exit(127);
        }
        _exit(0);
    }
    int status{};
    ::waitpid(child, &status, 0);
}

void short_press(const Options& options) {
    // KEYCODE_POWER = 26: sleeps when awake, wakes when asleep.
    run_detached({options.runc, "exec", options.container,
                  "/system/bin/input", "keyevent", "26"});
}

void long_press(const Options& options) {
    // Wake first so the menu is visible, then launch it. The menu itself is
    // an ordinary activity that calls the host power RPCs.
    run_detached({options.runc, "exec", options.container,
                  "/system/bin/input", "keyevent", "224"}); // KEYCODE_WAKEUP
    run_detached({options.runc, "exec", options.container,
                  "/system/bin/am", "start", "-n", options.power_menu});
}

void request_stock_session(const Options& options) {
    // Two quick taps ask the session broker for the stock reMarkable UI -
    // the symmetric gesture to the broker's own double tap back to Android.
    // The broker consumes the file; if it is not running the file just sits
    // there harmlessly until a broker appears.
    const int fd = ::open(options.session_request.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    (void)!::write(fd, "stock\n", 6);
    ::close(fd);
    std::cerr << "powerd: double tap -> requesting stock session\n";
}
}

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-android-powerd [--power DEV] [--runc PATH] [--container NAME]"
                     " [--long-press-ms N] [--inhibit PATH]\n";
        return 2;
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    std::signal(SIGCHLD, SIG_IGN);

    int fd = ::open(options.power_device.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        std::cerr << "power device unavailable: " << std::strerror(errno) << '\n';
        return 1;
    }
    // Durations and tap spacing come from kernel event timestamps: reading
    // both edges in one burst collapses read-time deltas to ~0 ms, which is
    // how a deliberate hold was once misread as a tap (docs/SESSION_SWITCH.md).
    int clock_id = CLOCK_MONOTONIC;
    ::ioctl(fd, EVIOCSCLOCKID, &clock_id);

    std::uint64_t pressed_at_us = 0;
    std::uint64_t last_release_us = 0;
    bool previous_was_short = false;
    bool key_down = false;
    while (running) {
        pollfd descriptor{fd, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, 500);
        if (ready < 0) { if (errno == EINTR) continue; break; }
        if (ready == 0) continue;
        input_event event{};
        const auto count = ::read(fd, &event, sizeof(event));
        if (count != static_cast<ssize_t>(sizeof(event))) continue;
        if (event.type != EV_KEY || event.code != KEY_POWER) continue;
        // A lab or maintenance flow can silence the button entirely.
        if (::access(options.inhibit.c_str(), F_OK) == 0) continue;
        const std::uint64_t stamp_us =
            static_cast<std::uint64_t>(event.input_event_sec) * 1'000'000ULL +
            static_cast<std::uint64_t>(event.input_event_usec);
        if (event.value == 1) {
            // Cancel host-side panel standby at the physical edge, before the
            // detached runc process and Android's SCREEN_ON broadcast can add
            // hundreds of milliseconds. This is deliberately sent for both
            // sleep and wake presses: on a normal sleep press Android's later
            // SCREEN_OFF edge starts a fresh transaction after the short
            // grace; during an in-flight standby it invalidates that older
            // transaction immediately.
            if (!notify_wake_edge(options))
                std::cerr << "powerd: sleep coordinator wake edge unavailable\n";
            pressed_at_us = stamp_us;
            key_down = true;
        } else if (event.value == 0 && key_down) {
            key_down = false;
            const std::uint64_t held_ms = stamp_us >= pressed_at_us
                                              ? (stamp_us - pressed_at_us) / 1000ULL
                                              : 0;
            const bool held_long =
                rm::android::session::is_long_press(held_ms, options.long_press_ms);
            const bool double_tap = rm::android::session::is_double_short_press(
                previous_was_short, last_release_us, !held_long, stamp_us,
                options.double_tap_ms);
            if (held_long || double_tap) {
                last_release_us = 0;
                previous_was_short = false;
            } else {
                last_release_us = stamp_us;
                previous_was_short = true;
            }
            if (double_tap)
                request_stock_session(options);
            else if (held_long)
                long_press(options);
            else
                short_press(options);
        }
    }
    ::close(fd);
    return 0;
}
