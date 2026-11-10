// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

bool wait_readable(int fd, int timeout_ms) {
    pollfd waiting{fd, POLLIN, 0};
    return ::poll(&waiting, 1, timeout_ms) == 1 && (waiting.revents & POLLIN) != 0;
}

bool expect_bytes(int fd, const std::string& expected) {
    if (!wait_readable(fd, 2000)) return false;
    std::array<char, 128> buffer{};
    const auto count = ::read(fd, buffer.data(), buffer.size());
    return count == static_cast<ssize_t>(expected.size()) &&
           std::string(buffer.data(), static_cast<std::size_t>(count)) == expected;
}

int connect_guest(const std::string& path) {
    // Reclaim deliberately removes and republishes the listener. Match the
    // bounded guest vendor behavior rather than racing a single connect
    // against that transition.
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                      sizeof(address)) == 0)
            return fd;
        ::close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

bool exercise_session(const std::string& path, int controller,
                      const std::string& request, const std::string& response) {
    const int guest = connect_guest(path);
    if (guest < 0) return false;
    bool ok = ::write(guest, request.data(), request.size()) ==
                  static_cast<ssize_t>(request.size()) &&
              expect_bytes(controller, request) &&
              ::write(controller, response.data(), response.size()) ==
                  static_cast<ssize_t>(response.size()) &&
              expect_bytes(guest, response);
    ::close(guest);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    return ok;
}

bool exercise_fragmented_and_coalesced_h4(const std::string& path, int controller) {
    const int guest = connect_guest(path);
    if (guest < 0) return false;
    const std::string command("\x01\x03\x0c\x00", 4);
    const std::string acl = std::string("\x02\x01\x00\x03\x00", 5) + "abc";

    // A partial stream write must not become a partial raw-HCI write.
    bool ok = ::write(guest, command.data(), 2) == 2;
    pollfd early{controller, POLLIN, 0};
    ok = ok && ::poll(&early, 1, 100) == 0;

    // Complete the command and coalesce a complete ACL packet into the same
    // stream write. The controller must still observe two packet records.
    const std::string remainder = command.substr(2) + acl;
    ok = ok && ::write(guest, remainder.data(), remainder.size()) ==
                   static_cast<ssize_t>(remainder.size()) &&
         expect_bytes(controller, command) && expect_bytes(controller, acl);
    ::close(guest);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    return ok;
}

bool file_contains(const std::string& path, const std::string& marker) {
    std::ifstream input(path);
    if (!input) return false;
    const std::string contents((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
    return contents.find(marker) != std::string::npos;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    char directory_template[] = "/tmp/rm-btd-test.XXXXXX";
    char* directory = ::mkdtemp(directory_template);
    if (directory == nullptr) return 3;
    const std::string socket_path = std::string(directory) + "/bridge.sock";
    const std::string status_path = std::string(directory) + "/status";

    int controller[2]{};
    // SEQPACKET makes each write into the fake raw HCI controller observable;
    // this catches accidental forwarding of multiple H4 packets in one write.
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, controller) < 0) return 4;
    const pid_t child = ::fork();
    if (child < 0) return 5;
    if (child == 0) {
        ::close(controller[0]);
        if (controller[1] != 3) {
            ::dup2(controller[1], 3);
            ::close(controller[1]);
        }
        const std::string uid = std::to_string(::getuid());
        const std::string gid = std::to_string(::getgid());
        ::execl(argv[1], argv[1], "--socket", socket_path.c_str(),
                "--status-file", status_path.c_str(), "--test-controller-fd", "3",
                "--idle-probe-ms", "1000", "--startup-keepalive-ms", "5000",
                "--socket-uid", uid.c_str(), "--socket-gid", gid.c_str(),
                "--client-uid", uid.c_str(), nullptr);
        ::_exit(127);
    }
    ::close(controller[1]);

    bool socket_ready = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (::access(socket_path.c_str(), F_OK) == 0) {
            socket_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const std::string reset("\x01\x03\x0c\x00", 4);
    const std::string reset_complete("\x04\x0e\x04\x01\x03\x0c\x00", 7);
    const std::string read_address("\x01\x09\x10\x00", 4);
    const std::string address_complete("\x04\x0e\x04\x01\x09\x10\x00", 7);
    // The broker must keep a clientless lease responsive while Android is
    // still booting. Answer one scheduled read-address probe before allowing
    // the first guest to attach.
    const bool startup_keepalive = socket_ready &&
                                   expect_bytes(controller[0], read_address) &&
                                   ::write(controller[0], address_complete.data(),
                                           address_complete.size()) ==
                                       static_cast<ssize_t>(address_complete.size());
    const bool first = startup_keepalive && exercise_session(
        socket_path, controller[0], reset, reset_complete);
    const bool second = first && exercise_session(
        socket_path, controller[0], read_address, address_complete);
    const bool framing = second &&
                         exercise_fragmented_and_coalesced_h4(socket_path, controller[0]);
    const bool telemetry = file_contains(status_path, "controller=ready\n") &&
                           file_contains(status_path, "lease=process\n");

    ::kill(child, SIGTERM);
    int status = 0;
    bool exited = false;
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (::waitpid(child, &status, WNOHANG) == child) {
            exited = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!exited) {
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
    }
    ::close(controller[0]);
    ::unlink(socket_path.c_str());
    ::unlink(status_path.c_str());
    ::rmdir(directory);

    if (!socket_ready) std::cerr << "bridge socket was not created\n";
    if (!startup_keepalive)
        std::cerr << "clientless startup lease was not kept responsive\n";
    if (!first) std::cerr << "first guest session did not bridge bytes\n";
    if (!second) std::cerr << "controller lease did not survive guest reconnect\n";
    if (!framing) std::cerr << "H4 stream fragmentation/coalescing was not recovered\n";
    if (!telemetry) std::cerr << "controller lease telemetry is incomplete\n";
    if (!exited) std::cerr << "bridge did not stop on SIGTERM\n";
    return socket_ready && startup_keepalive && first && second && framing &&
                   telemetry && exited &&
                   WIFEXITED(status)
               ? 0
               : 1;
}
