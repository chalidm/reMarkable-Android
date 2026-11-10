// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <linux/input.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t stopping = 0;
void request_stop(int) { stopping = 1; }

struct Options {
    std::string touch{"/dev/remarkable-touch"};
    std::string marker{"/dev/remarkable-marker"};
    std::string active{"/run/remarkable-android/startup-gate-active"};
    std::string ready{"/run/remarkable-android/ui-ready"};
    std::string request{"/run/remarkable-android/ui-ready-request"};
    std::string home_settled{"/run/remarkable-android/home-settled"};
    std::string display_pid{"/run/remarkable-android/displayd.pid"};
};

bool parse(int argc, char** argv, Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument != "--touch" && argument != "--marker" &&
            argument != "--active" && argument != "--ready" &&
            argument != "--request" && argument != "--home-settled" &&
            argument != "--display-pid") {
            return false;
        }
        if (++index >= argc) return false;
        if (argument == "--touch") options.touch = argv[index];
        else if (argument == "--marker") options.marker = argv[index];
        else if (argument == "--active") options.active = argv[index];
        else if (argument == "--ready") options.ready = argv[index];
        else if (argument == "--request") options.request = argv[index];
        else if (argument == "--home-settled") options.home_settled = argv[index];
        else options.display_pid = argv[index];
    }
    return true;
}

bool notify_service_manager(std::string_view message, std::string& error) {
    const char* notify_socket = std::getenv("NOTIFY_SOCKET");
    if (notify_socket == nullptr || *notify_socket == '\0') return true;
    const std::string_view path(notify_socket);
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "systemd notify socket path is too long";
        return false;
    }
    const int socket_fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (socket_fd < 0) {
        error = std::string("systemd notify socket: ") + std::strerror(errno);
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    socklen_t address_size{};
    if (path.front() == '@') {
        address.sun_path[0] = '\0';
        std::memcpy(address.sun_path + 1, path.data() + 1, path.size() - 1);
        address_size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
    } else {
        std::memcpy(address.sun_path, path.data(), path.size());
        address.sun_path[path.size()] = '\0';
        address_size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                              path.size() + 1);
    }
    const auto sent = ::sendto(socket_fd, message.data(), message.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr*>(&address), address_size);
    const int saved = errno;
    ::close(socket_fd);
    if (sent == static_cast<ssize_t>(message.size())) return true;
    error = std::string("systemd readiness notification: ") + std::strerror(saved);
    return false;
}

bool write_marker(const std::string& path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    constexpr std::string_view content{"active\n"};
    const bool written = ::write(fd, content.data(), content.size()) ==
        static_cast<ssize_t>(content.size());
    const int saved = errno;
    ::close(fd);
    errno = saved;
    return written;
}

int open_and_grab(const std::string& path) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    int last_error = ENODEV;
    do {
        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            if (::ioctl(fd, EVIOCGRAB, 1) == 0) return fd;
            last_error = errno;
            ::close(fd);
        } else {
            last_error = errno;
        }
        if (stopping) break;
        ::poll(nullptr, 0, 100);
    } while (std::chrono::steady_clock::now() < deadline);
    errno = last_error;
    return -1;
}

void release_grab(int& fd) {
    if (fd < 0) return;
    static_cast<void>(::ioctl(fd, EVIOCGRAB, 0));
    ::close(fd);
    fd = -1;
}

void wake_displayd(const std::string& pid_path) {
    std::ifstream input(pid_path);
    long parsed = 0;
    if (input >> parsed && parsed > 1)
        static_cast<void>(::kill(static_cast<pid_t>(parsed), SIGUSR2));
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-android-startup-gate [--touch PATH] [--marker PATH]"
                     " [--active PATH] [--ready PATH] [--request PATH]"
                     " [--home-settled PATH] [--display-pid PATH]\n";
        return 2;
    }
    struct sigaction action {};
    action.sa_handler = request_stop;
    ::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGINT, &action, nullptr) < 0 ||
        ::sigaction(SIGTERM, &action, nullptr) < 0) {
        std::cerr << "startup gate: cannot install signal handlers: "
                  << std::strerror(errno) << '\n';
        return 1;
    }

    // These files describe one container lifetime only. Clearing them before
    // the guest starts makes a previous successful boot incapable of opening
    // the gate for a new, only partly provisioned data image.
    static_cast<void>(::unlink(options.ready.c_str()));
    static_cast<void>(::unlink(options.request.c_str()));
    static_cast<void>(::unlink(options.home_settled.c_str()));
    static_cast<void>(::unlink(options.active.c_str()));

    int touch_fd = open_and_grab(options.touch);
    if (touch_fd < 0) {
        const int saved = errno;
        std::cerr << "startup gate: cannot secure " << options.touch << ": "
                  << std::strerror(saved) << '\n';
        return 1;
    }
    int marker_fd = open_and_grab(options.marker);
    if (marker_fd < 0) {
        const int saved = errno;
        release_grab(touch_fd);
        std::cerr << "startup gate: cannot secure " << options.marker << ": "
                  << std::strerror(saved) << '\n';
        return 1;
    }
    if (!write_marker(options.active)) {
        const int saved = errno;
        release_grab(touch_fd);
        release_grab(marker_fd);
        static_cast<void>(::unlink(options.active.c_str()));
        std::cerr << "startup gate: cannot publish " << options.active << ": "
                  << std::strerror(saved) << '\n';
        return 1;
    }
    wake_displayd(options.display_pid);
    std::string notify_error;
    if (!notify_service_manager(
            "READY=1\nSTATUS=Holding touch and pen until Android Home is ready",
            notify_error)) {
        release_grab(touch_fd);
        release_grab(marker_fd);
        static_cast<void>(::unlink(options.active.c_str()));
        std::cerr << notify_error << '\n';
        return 1;
    }

    bool released = false;
    while (!stopping) {
        if (!released && ::access(options.ready.c_str(), F_OK) == 0) {
            release_grab(touch_fd);
            release_grab(marker_fd);
            static_cast<void>(::unlink(options.active.c_str()));
            released = true;
            notify_error.clear();
            static_cast<void>(notify_service_manager(
                "STATUS=Android Home ready; touch and pen released", notify_error));
            std::cerr << "startup gate: current Android Home is ready; input released\n";
        }
        ::poll(nullptr, 0, 100);
    }
    release_grab(touch_fd);
    release_grab(marker_fd);
    static_cast<void>(::unlink(options.active.c_str()));
    return 0;
}
