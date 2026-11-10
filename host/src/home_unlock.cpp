// SPDX-License-Identifier: GPL-3.0-or-later
// Boot-time coordinator only. Authentication and the PIN pad are stock Xochitl.
#include "rm_android/home_unlock.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace policy = rm::android::unlock;
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
constexpr auto ui_unit = "rm-android-unlock-ui.service";
constexpr auto owned_path = "/run/rm-android-unlock/requested";
constexpr auto state_path = "/run/rm-android-unlock/state";

std::uint64_t monotonic_us() {
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

std::optional<std::string> read_file(const char* path, std::size_t limit, bool secure = false) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return {};
    struct stat metadata{};
    if (::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode)
        || (secure && (metadata.st_uid != 0 || (metadata.st_mode & 0022)))) {
        ::close(fd); return {};
    }
    std::string value;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || value.size() + static_cast<std::size_t>(count) > limit) {
            ::close(fd); return {};
        }
        if (!count) break;
        value.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(fd); return value;
}

bool write_file(const char* path, const std::string& value, bool exclusive = false) {
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW
        | (exclusive ? O_EXCL : O_TRUNC), 0600);
    if (fd < 0) return false;
    const auto count = ::write(fd, value.data(), value.size());
    const bool ok = count == static_cast<ssize_t>(value.size());
    ::close(fd); return ok;
}

bool state(const char* value) {
    std::cerr << "home-unlock: " << value << '\n';
    return write_file(state_path, std::string(value) + "\n");
}

bool home_ready() {
    struct stat metadata{};
    if (::stat("/dev/mapper/home-encrypted-disk", &metadata) != 0 || !S_ISBLK(metadata.st_mode)) return false;
    // PID 1's view avoids interpreting a service sandbox's read-only overmount
    // as the real home filesystem. This does not open anything under /home.
    const auto mounts = read_file("/proc/1/mountinfo", 1024 * 1024);
    return mounts && policy::encrypted_home_mounted(*mounts, major(metadata.st_rdev), minor(metadata.st_rdev));
}

bool pending_request() {
    DIR* directory = ::opendir("/run/systemd/ask-password");
    if (!directory) return false;
    bool pending = false;
    while (auto* entry = ::readdir(directory)) {
        const std::string name = entry->d_name;
        if (name.rfind("ask.", 0) != 0) continue;
        const auto contents = read_file(("/run/systemd/ask-password/" + name).c_str(), 8192, true);
        const auto request = contents ? policy::homekey_request(*contents, monotonic_us()) : std::nullopt;
        if (request && ::kill(request->pid, 0) == 0) { pending = true; break; }
    }
    ::closedir(directory); return pending;
}

struct Command { bool ok{}; std::string output; };
Command systemctl(std::initializer_list<const char*> arguments) {
    int pipefd[2];
    if (::pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) != 0) return {};
    const pid_t child = ::fork();
    if (child < 0) { ::close(pipefd[0]); ::close(pipefd[1]); return {}; }
    if (!child) {
        const int null = ::open("/dev/null", O_RDWR);
        if (null < 0 || ::dup2(null, STDIN_FILENO) < 0 || ::dup2(null, STDERR_FILENO) < 0
            || ::dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
        ::close(pipefd[0]); ::close(pipefd[1]); ::close(null);
        std::vector<const char*> argv{"/usr/bin/systemctl", "--system", "--no-pager", "--no-ask-password"};
        argv.insert(argv.end(), arguments.begin(), arguments.end()); argv.push_back(nullptr);
        ::execv(argv[0], const_cast<char* const*>(argv.data())); _exit(127);
    }
    ::close(pipefd[1]);
    Command result;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    std::array<char, 1024> buffer{};
    for (;;) {
        const auto count = ::read(pipefd[0], buffer.data(), buffer.size());
        if (count > 0) result.output.append(buffer.data(), static_cast<std::size_t>(count));
        int status = 0;
        const auto reaped = ::waitpid(child, &status, WNOHANG);
        if (reaped == child) {
            // Drain the final write after waitpid; no output is a state of its own.
            for (;;) {
                const auto tail = ::read(pipefd[0], buffer.data(), buffer.size());
                if (tail <= 0) break;
                result.output.append(buffer.data(), static_cast<std::size_t>(tail));
            }
            result.ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && result.output.size() <= 8192;
            break;
        }
        if (reaped < 0 || result.output.size() > 8192 || std::chrono::steady_clock::now() >= deadline) {
            ::kill(child, SIGKILL);
            while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    ::close(pipefd[0]); return result;
}

std::optional<std::string> property(const char* unit, const char* name) {
    const auto reply = systemctl({"show", unit, "--value", "--property", name});
    if (!reply.ok) return {};
    std::string value = reply.output;
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    if (value.empty()) return {};
    return value;
}

bool inactive(const char* unit) {
    const auto active = property(unit, "ActiveState");
    const auto pid = property(unit, "MainPID");
    return active && (*active == "inactive" || *active == "failed") && pid && *pid == "0";
}

bool other_owners_stopped() {
    for (const auto* unit : {"xochitl.service", "rm-android-displayd.service", "rm-android-startup-gate.service",
                            "rm-androidd.service", "rm-inkd.service", "rm-android-sessiond.service"}) {
        if (!inactive(unit)) return false;
    }
    return true;
}

bool remove_panel_lock() {
    struct stat metadata{};
    if (::lstat("/tmp/epframebuffer.lock", &metadata) != 0) return errno == ENOENT;
    if (!S_ISREG(metadata.st_mode) || metadata.st_uid != 0) return false;
    return ::unlink("/tmp/epframebuffer.lock") == 0;
}

bool cleanup() {
    const auto owned = read_file(owned_path, 64, true);
    if (!owned) return inactive(ui_unit); // never touch a different panel owner's lock
    if (*owned != "stock-home-unlock\n") return false;
    if (!systemctl({"--no-block", "stop", ui_unit}).ok) return false;
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!inactive(ui_unit)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(100ms);
    }
    const auto result = property(ui_unit, "Result");
    if (!result || *result != "success" || !other_owners_stopped() || !remove_panel_lock()) return false;
    return ::unlink(owned_path) == 0;
}

int run() {
    if (!cleanup()) { state("blocked-previous-ui-cleanup"); return 1; }
    if (!state("waiting-for-encrypted-home")) return 1;
    bool owned = false;
    auto last_progress = std::chrono::steady_clock::now();
    while (!stopping) {
        const auto cryptor = property("homecryptor.service", "ActiveState");
        const auto ui = owned ? property(ui_unit, "ActiveState") : std::optional<std::string>{"inactive"};
        const bool pending = pending_request();
        const bool ready = home_ready() && cryptor && *cryptor == "active";
        const auto action = policy::decide({ready, pending,
            !cryptor || *cryptor == "failed", owned,
            !ui || (owned && (*ui == "failed" || *ui == "inactive")), false});
        if (action == policy::Action::ready) {
            if (!inactive(ui_unit)) { state("blocked-unexpected-ui-owner"); return 1; }
            return state("ready-encrypted-home-unlocked") ? 0 : 1;
        }
        if (action == policy::Action::fail) { state("blocked-stock-unlock-service-failed"); break; }
        if (action == policy::Action::start_stock_ui) {
            if (!other_owners_stopped() || !inactive(ui_unit)
                || !write_file(owned_path, "stock-home-unlock\n", true)) {
                state("blocked-display-or-input-owner"); break;
            }
            owned = true;
            if (!state("waiting-for-stock-passcode") || !systemctl({"--no-block", "start", ui_unit}).ok) {
                state("blocked-stock-ui-start"); break;
            }
            // The queued start may briefly still report inactive; wait only for
            // service activation, not for PIN entry (which has no timeout).
            bool started = false;
            const auto deadline = std::chrono::steady_clock::now() + 30s;
            while (!stopping && std::chrono::steady_clock::now() < deadline) {
                const auto active = property(ui_unit, "ActiveState");
                if (active && *active == "active") { started = true; break; }
                if (!active || *active == "failed") break;
                std::this_thread::sleep_for(100ms);
            }
            if (!started) { state("blocked-stock-ui-activation"); break; }
        }
        if (action == policy::Action::stop_stock_ui) {
            if (!state("releasing-stock-display-and-input") || !cleanup()) {
                state("blocked-stock-ui-clean-stop"); return 1;
            }
            // Mount must still be present after teardown; never trust a marker.
            if (!home_ready()) { state("blocked-home-disappeared"); return 1; }
            return state("ready-encrypted-home-unlocked") ? 0 : 1;
        }
        if (pending) last_progress = std::chrono::steady_clock::now();
        // No PIN-entry deadline. Only fail a stalled/missing producer or mount
        // after five minutes without any live homekey request.
        if (std::chrono::steady_clock::now() - last_progress > 300s) {
            state("blocked-no-unlock-progress"); break;
        }
        std::this_thread::sleep_for(250ms);
    }
    if (!cleanup()) state("blocked-ui-cleanup-incomplete");
    return 1;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--probe") {
        std::cout << "encrypted_home_mounted=" << home_ready() << "\nhomekey_request_pending=" << pending_request() << '\n';
        return 0;
    }
    if (::geteuid() != 0) { std::cerr << "home-unlock: root service required\n"; return 1; }
    if (argc == 2 && std::string_view(argv[1]) == "--cleanup") return cleanup() ? 0 : 1;
    if (argc != 1) { std::cerr << "usage: rm-android-home-unlock [--probe|--cleanup]\n"; return 2; }
    ::signal(SIGTERM, stop); ::signal(SIGINT, stop);
    return run();
}
