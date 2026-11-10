// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/control_auth.hpp"
#include "rm_android/ink_protocol.hpp"
#include "rm_android/ink_state.hpp"
#include "rm_android/input_transform.hpp"
#include "rm_android/json_rpc.hpp"
#include "rm_android/frame_protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/input.h>
#include <mutex>
#include <poll.h>
#include <sched.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
struct Options {
    std::string input{"/dev/remarkable-marker"};
    std::string control{"/run/remarkable-android-guest/ink-control.sock"};
    std::string render{"/run/remarkable-android/ink-render.sock"};
    std::string power{"/run/remarkable-android-guest/control.sock"};
    // Host-owned diagnostic state. Gesture authority remains here beside the
    // raw marker input; finger input is deliberately never a pen-refresh edge.
    std::string pen_refresh_state{"/run/remarkable-android/pen-refresh-active"};
    std::string runc{"/usr/bin/runc"};
    std::string container{"rm-android"};
    std::string quick_mode_receiver{
        "com.remarkable.eink.center/.NavButtonReceiver"};
    std::string quick_mode_action{
        "com.remarkable.eink.center.action.SHOW_QUICK_MODE"};
};

bool write_pen_refresh_state(const std::string& path, bool enabled) {
    const std::string temporary = path + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const char value[] = {'0', '\n'};
    char selected[sizeof(value)];
    std::memcpy(selected, value, sizeof(value));
    selected[0] = enabled ? '1' : '0';
    const bool written = ::write(fd, selected, sizeof(selected)) ==
                         static_cast<ssize_t>(sizeof(selected));
    const int close_result = ::close(fd);
    if (!written || close_result != 0 || ::rename(temporary.c_str(), path.c_str()) != 0) {
        static_cast<void>(::unlink(temporary.c_str()));
        return false;
    }
    return true;
}

std::uint64_t event_ns(const input_event& event) {
    return static_cast<std::uint64_t>(event.time.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(event.time.tv_usec) * 1000ULL;
}

std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

rm::android::InkEventWire make_event(rm::android::InkEventKind kind,
                                     std::uint64_t event_time_ns,
                                     std::uint64_t observed_time_ns = 0) {
    rm::android::InkEventWire event{};
    event.magic = rm::android::kInkMagic;
    event.version = rm::android::kInkProtocolVersion;
    event.size = sizeof(event);
    event.kind = kind;
    event.event_time_ns = event_time_ns;
    event.observed_time_ns = observed_time_ns;
    return event;
}

// A long stroke can outlive both Android's one-shot interaction hint and the
// marker driver's initial bus-frequency pulse. Re-arm the existing host CPU
// boost controller from a worker so socket latency can never delay evdev.
// androidd remains the single owner of cpufreq restoration and its low-power,
// interactive and thermal guards continue to apply.
class PowerBoostRequester {
public:
    explicit PowerBoostRequester(std::string socket_path)
        : socket_path_(std::move(socket_path)), worker_([this] { run(); }) {}
    ~PowerBoostRequester() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
    PowerBoostRequester(const PowerBoostRequester&) = delete;
    PowerBoostRequester& operator=(const PowerBoostRequester&) = delete;

    void request() {
        {
            std::lock_guard lock(mutex_);
            pending_ = true;
        }
        changed_.notify_one();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            changed_.wait(lock, [&] { return stopping_ || pending_; });
            if (stopping_) break;
            pending_ = false;
            lock.unlock();
            send_boost();
            lock.lock();
        }
    }

    void send_boost() const {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (socket_path_.size() >= sizeof(address.sun_path)) return;
        std::memcpy(address.sun_path, socket_path_.c_str(), socket_path_.size() + 1);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        timeval timeout{0, 200000};
        static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)));
        static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
            static constexpr char request[] =
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"power.boost\","
                "\"params\":{\"durationMs\":900}}\n";
            static_cast<void>(::send(fd, request, sizeof(request) - 1, MSG_NOSIGNAL));
            std::array<char, 256> response{};
            static_cast<void>(::recv(fd, response.data(), response.size(), 0));
        }
        ::close(fd);
    }

    std::string socket_path_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool pending_{};
    bool stopping_{};
    std::thread worker_;
};

void run_detached(const std::vector<std::string>& arguments) {
    const pid_t child = ::fork();
    if (child < 0) return;
    if (child == 0) {
        const pid_t grandchild = ::fork();
        if (grandchild == 0) {
            const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0) {
                static_cast<void>(::dup2(null_fd, STDIN_FILENO));
                static_cast<void>(::dup2(null_fd, STDOUT_FILENO));
                static_cast<void>(::dup2(null_fd, STDERR_FILENO));
            }
            std::vector<char*> argv;
            argv.reserve(arguments.size() + 1);
            for (const auto& argument : arguments)
                argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            ::execv(argv[0], argv.data());
            _exit(127);
        }
        _exit(0);
    }
    int status{};
    static_cast<void>(::waitpid(child, &status, 0));
}

// Launching Android UI can block in runc while the guest is busy. Keep that
// work off the real-time evdev loop and collapse repeated requests into one.
class QuickModeRequester {
public:
    explicit QuickModeRequester(const Options& options)
        : runc_(options.runc), container_(options.container),
          receiver_(options.quick_mode_receiver), action_(options.quick_mode_action),
          worker_([this] { run(); }) {}
    ~QuickModeRequester() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
    QuickModeRequester(const QuickModeRequester&) = delete;
    QuickModeRequester& operator=(const QuickModeRequester&) = delete;

    void request() {
        {
            std::lock_guard lock(mutex_);
            pending_ = true;
        }
        changed_.notify_one();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            changed_.wait(lock, [&] { return stopping_ || pending_; });
            if (stopping_) break;
            pending_ = false;
            lock.unlock();
            run_detached({runc_, "exec", "--user", "1000:1000", container_,
                          "/system/bin/am", "broadcast", "--user", "0",
                          "--receiver-foreground", "-a", action_, "-n", receiver_});
            lock.lock();
        }
    }

    std::string runc_;
    std::string container_;
    std::string receiver_;
    std::string action_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool pending_{};
    bool stopping_{};
    std::thread worker_;
};

/* The marker device is reached through the project's own udev alias
 * (90-remarkable-android-input.rules creates SYMLINK+="remarkable-marker").
 * Opening a symlink with O_NOFOLLOW fails with ELOOP, so resolve the alias
 * first and keep O_NOFOLLOW for the resolved node.  The resolved path must
 * still be an evdev node, so a redirected alias cannot point the daemon at an
 * arbitrary file. */
int open_marker_input(const std::string& configured) {
    std::array<char, PATH_MAX> resolved{};
    // The alias is created by udev once the Elan marker has probed on SPI,
    // which can be well after systemd-udev-settle reports done.  Wait for it
    // rather than failing the unit into its StartLimitAction=reboot.
    constexpr int attempts = 600;   /* 60 s at 100 ms */
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (::realpath(configured.c_str(), resolved.data()) != nullptr) break;
        if (errno != ENOENT) return -1;
        if (attempt == 0) std::cerr << "waiting for the marker input at " << configured << '\n';
        if (attempt + 1 == attempts) { errno = ENOENT; return -1; }
        ::usleep(100000);
    }
    const std::string target(resolved.data());
    if (target.rfind("/dev/input/event", 0) != 0) {
        errno = EINVAL;
        return -1;
    }
    const int fd = ::open(target.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat status {};
    if (::fstat(fd, &status) != 0 || !S_ISCHR(status.st_mode)) {
        ::close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

// Android's InputReader and rm-inkd normally share the physical marker node.
// Pen Refresh is different: its gestures are host controls, not app input, so
// the daemon must become the evdev device's sole recipient for the lifetime of
// that mode. EVIOCGRAB does not stop this fd receiving events; it stops every
// other open fd (including the bind-mounted Android node) from receiving them.
class ExclusiveMarkerInput {
public:
    explicit ExclusiveMarkerInput(int fd) noexcept : fd_(fd) {}
    ExclusiveMarkerInput(const ExclusiveMarkerInput&) = delete;
    ExclusiveMarkerInput& operator=(const ExclusiveMarkerInput&) = delete;

    [[nodiscard]] bool acquire() noexcept { return set(true); }
    [[nodiscard]] bool release() noexcept { return set(false); }
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    [[nodiscard]] bool set(bool requested) noexcept {
        if (requested == held_) return true;
        if (::ioctl(fd_, EVIOCGRAB, requested ? 1 : 0) != 0) return false;
        held_ = requested;
        return true;
    }

    int fd_;
    bool held_{};
};

int make_control_socket(const Options& options) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (options.control.size() >= sizeof(address.sun_path)) return -1;
    std::memcpy(address.sun_path, options.control.c_str(), options.control.size() + 1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    ::unlink(options.control.c_str());
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
        ::chmod(options.control.c_str(), 0660) < 0 ||
        ::chown(options.control.c_str(), 0, rm::android::kHostInkGroup) < 0 ||
        ::listen(fd, 4) < 0) {
        ::close(fd); return -1;
    }
    return fd;
}

bool authenticate_ink_peer(int client) {
    rm::android::LocalPeerIdentity identity;
    if (!rm::android::read_local_peer_identity(client, identity)) return false;
    // Old persistent data can retain these packages in android.uid.system,
    // whose permission GIDs are shared across unrelated platform apps.
    if (identity.uid == 1000) return false;
    constexpr std::array required{
        rm::android::kHostControlGroup, rm::android::kHostInkGroup};
    return rm::android::authorize_local_peer(identity, required);
}

bool bound_control_io(int client) {
    const timeval timeout{2, 0};
    return ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                        sizeof(timeout)) == 0 &&
           ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                        sizeof(timeout)) == 0;
}

/* rm-android-displayd is Type=simple, so systemd treats it as started the
 * moment it forks -- several seconds before it has bound the render socket.
 * An immediate connect therefore loses a startup race and, with
 * StartLimitAction=reboot on this unit, took the whole device down.  Wait for
 * the peer instead of failing on the first attempt. */
int connect_render_socket(const Options& options) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (options.render.size() >= sizeof(address.sun_path)) return -1;
    std::memcpy(address.sun_path, options.render.c_str(), options.render.size() + 1);

    constexpr int attempts = 600;   /* 60 s at 100 ms, well inside the
                                     * container's 180 s start timeout */
    for (int attempt = 0; attempt < attempts; ++attempt) {
        const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0)
            return fd;
        const int failure = errno;
        ::close(fd);
        if (failure != ENOENT && failure != ECONNREFUSED) {
            errno = failure;
            return -1;
        }
        if (attempt == 0)
            std::cerr << "waiting for the display bridge at " << options.render << '\n';
        ::usleep(100000);
    }
    errno = ETIMEDOUT;
    return -1;
}

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        if (++i >= argc) return false;
        const std::string argument = argv[i - 1];
        if (argument == "--input") options.input = argv[i];
        else if (argument == "--control") options.control = argv[i];
        else if (argument == "--render") options.render = argv[i];
        else if (argument == "--power") options.power = argv[i];
        else if (argument == "--pen-refresh-state") options.pen_refresh_state = argv[i];
        else if (argument == "--runc") options.runc = argv[i];
        else if (argument == "--container") options.container = argv[i];
        else if (argument == "--quick-mode-receiver") options.quick_mode_receiver = argv[i];
        else if (argument == "--quick-mode-action") options.quick_mode_action = argv[i];
        else return false;
    }
    return true;
}

bool valid_owner(const std::string& owner) {
    if (owner.empty() || owner.size() > 64) return false;
    return std::all_of(owner.begin(), owner.end(), [](unsigned char character) {
        return std::isalnum(character) != 0 || character == '.' || character == '-' ||
               character == '_' || character == ':';
    });
}
}

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "usage: rm-inkd [--input DEVICE] [--control SOCKET] [--render SOCKET]"
                     " [--power SOCKET] [--pen-refresh-state PATH] [--runc PATH]"
                     " [--container NAME] [--quick-mode-receiver COMPONENT]"
                     " [--quick-mode-action ACTION]\n";
        return 2;
    }
    // /run survives a service restart, so fail closed before opening either
    // broker. The file is diagnostic state only, but it must never claim that
    // marker gestures are armed after the marker-side authority restarted.
    if (!write_pen_refresh_state(options.pen_refresh_state, false)) {
        std::cerr << "cannot initialize pen-refresh state " << options.pen_refresh_state
                  << ": " << std::strerror(errno) << '\n';
        return 1;
    }
    const int input_fd = open_marker_input(options.input);
    if (input_fd < 0) {
        std::cerr << "marker input " << options.input << ": " << std::strerror(errno) << '\n';
        return 1;
    }
    int clock_id = CLOCK_MONOTONIC;
    static_cast<void>(::ioctl(input_fd, EVIOCSCLOCKID, &clock_id));
    const int control_fd = make_control_socket(options);
    const int render_fd = connect_render_socket(options);
    if (control_fd < 0 || render_fd < 0) {
        std::cerr << "ink IPC initialization failed: " << std::strerror(errno) << '\n';
        return 1;
    }
    PowerBoostRequester power_boost(options.power);
    QuickModeRequester quick_mode(options);

    input_absinfo marker_x{};
    input_absinfo marker_y{};
    if (::ioctl(input_fd, EVIOCGABS(ABS_X), &marker_x) != 0 ||
        ::ioctl(input_fd, EVIOCGABS(ABS_Y), &marker_y) != 0 ||
        marker_x.maximum <= marker_x.minimum || marker_y.maximum <= marker_y.minimum) {
        std::cerr << "cannot query marker axis ranges: " << std::strerror(errno) << '\n';
        return 1;
    }
    rm::android::InputTransform transform(
        {marker_x.minimum, marker_x.maximum}, {marker_y.minimum, marker_y.maximum},
        static_cast<std::int32_t>(rm::android::kDisplayWidth),
        static_cast<std::int32_t>(rm::android::kDisplayHeight));
    std::cerr << "inkd: marker axes " << marker_x.minimum << ".." << marker_x.maximum
              << " x " << marker_y.minimum << ".." << marker_y.maximum << " -> "
              << rm::android::kDisplayWidth << "x" << rm::android::kDisplayHeight << '\n';
    rm::android::InkState state;
    std::int32_t raw_x{};
    std::int32_t raw_y{};
    std::uint16_t pressure{};
    bool touching{};
    bool eraser{};
    bool reported_touching{};
    bool pen_refresh_enabled{};
    bool explicit_frame_commits{};
    bool automatic_frame_commits{};
    std::uint32_t rgba = 0xff000000U;
    std::uint32_t stroke_sequence{};
    std::uint64_t next_boost_ns{};
    rm::android::InkLease lease;
    rm::android::PenRefreshGesture pen_refresh_gesture;
    ExclusiveMarkerInput exclusive_marker(input_fd);

    const auto disable_session = [&] {
        state.disable();
        auto clear = make_event(rm::android::InkEventKind::clear, 0, steady_now_ns());
        clear.rgba = rgba;
        static_cast<void>(::send(render_fd, &clear, sizeof(clear), MSG_NOSIGNAL));
        reported_touching = false;
        explicit_frame_commits = false;
        automatic_frame_commits = false;
        stroke_sequence = 0;
        next_boost_ns = 0;
        lease.clear();
    };

    // The pen-to-panel path is latency-critical end to end: keep the event
    // loop scheduled through SurfaceFlinger bursts and memory reclaim. RT is
    // best-effort - an unprivileged run logs once and continues.
    {
        sched_param rt{};
        rt.sched_priority = 10;
        if (::sched_setscheduler(0, SCHED_FIFO, &rt) != 0)
            std::cerr << "inkd: SCHED_FIFO unavailable; continuing best-effort\n";
    }

    pollfd descriptors[2]{{input_fd, POLLIN, 0}, {control_fd, POLLIN, 0}};
    for (;;) {
        int timeout_ms = -1;
        if (const auto deadline = lease.deadline_ns()) {
            const auto now = steady_now_ns();
            if (now >= *deadline) timeout_ms = 0;
            else {
                const auto remaining_ms = (*deadline - now + 999'999ULL) / 1'000'000ULL;
                timeout_ms = static_cast<int>(std::min<std::uint64_t>(remaining_ms, INT_MAX));
            }
        }
        const int ready = ::poll(descriptors, 2, timeout_ms);
        if (ready < 0) { if (errno == EINTR) continue; break; }
        if (lease.expired(steady_now_ns())) {
            std::cerr << "ink control lease expired for " << lease.owner() << '\n';
            disable_session();
        }
        if (ready == 0) continue;
        // Frame-commit RPCs are diagnostic/arbitration metadata; raw marker
        // input is the latency-critical stream. If both are ready, drain the
        // kernel events first and service the still-readable control socket on
        // the next poll iteration.
        if ((descriptors[1].revents & POLLIN) != 0 &&
            (descriptors[0].revents & POLLIN) == 0) {
            const int client = ::accept4(control_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (client >= 0) {
                if (!authenticate_ink_peer(client) || !bound_control_io(client)) {
                    std::cerr << "inkd: rejected unauthorized or unbounded control peer\n";
                    ::close(client);
                    continue;
                }
                std::array<char, 4096> buffer{};
                const auto count = ::read(client, buffer.data(), buffer.size() - 1);
                rm::android::JsonRpcRequest invalid;
                std::string response;
                if (count > 0) {
                    std::string raw(buffer.data(), static_cast<std::size_t>(count));
                    while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r')) raw.pop_back();
                    std::string error;
                    auto request = rm::android::parse_json_rpc_request(raw, error);
                    if (!request) response = rm::android::json_rpc_error(invalid, -32700, error);
                    else if (request->method == "ink.enable") {
                        const auto x = rm::android::json_integer_field(raw, "x").value_or(0);
                        const auto y = rm::android::json_integer_field(raw, "y").value_or(0);
                        const auto width = rm::android::json_integer_field(raw, "width")
                            .value_or(rm::android::kDisplayWidth);
                        const auto height = rm::android::json_integer_field(raw, "height")
                            .value_or(rm::android::kDisplayHeight);
                        const auto brush = rm::android::json_integer_field(raw, "brushWidth").value_or(3);
                        const auto color = rm::android::json_integer_field(raw, "rgba").value_or(0xff000000U);
                        const auto commits =
                            rm::android::json_integer_field(raw, "frameCommits").value_or(0);
                        const auto requested_mode =
                            rm::android::json_integer_field(raw, "commitMode");
                        const auto commit_mode = requested_mode.value_or(commits != 0 ? 1 : 0);
                        const auto owner =
                            rm::android::json_string_field(raw, "owner").value_or("legacy");
                        const auto lease_ms =
                            rm::android::json_integer_field(raw, "leaseMs").value_or(0);
                        if (pen_refresh_enabled) {
                            response = rm::android::json_rpc_error(
                                *request, -32002,
                                "pen refresh mode must be disabled before predictive ink");
                        } else if (x < 0 || y < 0 ||
                            x >= rm::android::kDisplayWidth ||
                            y >= rm::android::kDisplayHeight ||
                            width <= 0 || height <= 0 ||
                            width > rm::android::kDisplayWidth - x ||
                            height > rm::android::kDisplayHeight - y ||
                            brush < 1 || brush > 32 ||
                            color < 0 || color > UINT32_MAX ||
                            (commits != 0 && commits != 1) || commit_mode < 0 ||
                            commit_mode > 2 ||
                            (requested_mode && commits != 0 && commit_mode != 1) ||
                            !valid_owner(owner) || lease_ms < 0 || lease_ms > 60'000 ||
                            (commit_mode == 2 && lease_ms < 1'000)) {
                            response = rm::android::json_rpc_error(*request, -32602, "invalid ink bounds or brush");
                        } else {
                            rgba = static_cast<std::uint32_t>(color);
                            explicit_frame_commits = commit_mode == 1;
                            automatic_frame_commits = commit_mode == 2;
                            state.enable({static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                                          static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)},
                                         rgba, static_cast<std::uint16_t>(brush));
                            lease.activate(owner, static_cast<std::uint64_t>(lease_ms),
                                           steady_now_ns());
                            auto session = make_event(rm::android::InkEventKind::session_start, 0,
                                                      steady_now_ns());
                            session.reserved = explicit_frame_commits
                                ? rm::android::ink_flag_explicit_frame_commits
                                : (automatic_frame_commits
                                    ? rm::android::ink_flag_automatic_frame_commits
                                    : rm::android::ink_flag_none);
                            static_cast<void>(::send(render_fd, &session, sizeof(session),
                                                     MSG_NOSIGNAL));
                            reported_touching = false;
                            stroke_sequence = 0;
                            response = rm::android::json_rpc_result(*request, "{\"enabled\":true}");
                        }
                    } else if (request->method == "ink.penRefresh") {
                        const auto enabled =
                            rm::android::json_integer_field(raw, "enabled").value_or(-1);
                        if (enabled != 0 && enabled != 1) {
                            response = rm::android::json_rpc_error(
                                *request, -32602, "enabled must be 0 or 1");
                        } else if (enabled == 1 && !pen_refresh_enabled) {
                            // Never seize the stream after Android has already
                            // received a down event: withholding its matching
                            // lift would strand a pressed stylus in InputReader.
                            if (touching) {
                                response = rm::android::json_rpc_error(
                                    *request, -32004,
                                    "lift the marker before enabling pen refresh");
                            } else if (!exclusive_marker.acquire()) {
                                std::cerr << "pen refresh exclusive marker grab: "
                                          << std::strerror(errno) << '\n';
                                response = rm::android::json_rpc_error(
                                    *request, -32005,
                                    "could not reserve marker input for pen refresh");
                            } else if (!write_pen_refresh_state(
                                           options.pen_refresh_state, true)) {
                                const int publish_error = errno;
                                if (!exclusive_marker.release())
                                    std::cerr << "pen refresh marker-grab rollback: "
                                              << std::strerror(errno) << '\n';
                                errno = publish_error;
                                response = rm::android::json_rpc_error(
                                    *request, -32003, "could not publish pen refresh state");
                            } else {
                                // Pen-refresh owns the physical stream now.
                                // Retire universal fast ink or a write overlay
                                // before accepting the first host gesture.
                                if (state.enabled()) disable_session();
                                pen_refresh_enabled = true;
                                pen_refresh_gesture.reset();
                                std::cerr << "pen refresh exclusive marker grab acquired\n";
                                response = rm::android::json_rpc_result(
                                    *request, "{\"enabled\":true}");
                            }
                        } else if (enabled == 0 && pen_refresh_enabled) {
                            // As on enable, do not create an unmatched partial
                            // contact in Android by releasing a live gesture.
                            if (touching) {
                                response = rm::android::json_rpc_error(
                                    *request, -32004,
                                    "lift the marker before disabling pen refresh");
                            } else if (!write_pen_refresh_state(
                                           options.pen_refresh_state, false)) {
                                response = rm::android::json_rpc_error(
                                    *request, -32003, "could not clear pen refresh state");
                            } else if (!exclusive_marker.release()) {
                                const int release_error = errno;
                                if (!write_pen_refresh_state(options.pen_refresh_state, true))
                                    std::cerr << "pen refresh state rollback failed: "
                                              << std::strerror(errno) << '\n';
                                errno = release_error;
                                std::cerr << "pen refresh exclusive marker release: "
                                          << std::strerror(errno) << '\n';
                                response = rm::android::json_rpc_error(
                                    *request, -32005,
                                    "could not release marker input from pen refresh");
                            } else {
                                pen_refresh_enabled = false;
                                pen_refresh_gesture.reset();
                                std::cerr << "pen refresh exclusive marker grab released\n";
                                response = rm::android::json_rpc_result(
                                    *request, "{\"enabled\":false}");
                            }
                        } else {
                            response = rm::android::json_rpc_result(
                                *request, enabled == 1
                                    ? "{\"enabled\":true}" : "{\"enabled\":false}");
                        }
                    } else if (request->method == "ink.status") {
                        response = rm::android::json_rpc_result(
                            *request, std::string("{\"enabled\":") +
                                (state.enabled() ? "true" : "false") +
                                ",\"penRefresh\":" +
                                (pen_refresh_enabled ? "true" : "false") +
                                ",\"penInputExclusive\":" +
                                (exclusive_marker.held() ? "true" : "false") + "}");
                    } else if (request->method == "ink.renew") {
                        const auto owner =
                            rm::android::json_string_field(raw, "owner").value_or("legacy");
                        const auto lease_ms =
                            rm::android::json_integer_field(raw, "leaseMs").value_or(0);
                        if (!state.enabled() || !valid_owner(owner) || lease_ms < 1'000 ||
                            lease_ms > 60'000 ||
                            !lease.renew(owner, static_cast<std::uint64_t>(lease_ms),
                                         steady_now_ns())) {
                            response = rm::android::json_rpc_error(
                                *request, -32001, "ink session is unavailable or owned elsewhere");
                        } else {
                            response = rm::android::json_rpc_result(
                                *request, "{\"renewed\":true}");
                        }
                    } else if (request->method == "ink.disable") {
                        const auto owner =
                            rm::android::json_string_field(raw, "owner").value_or("legacy");
                        if (!valid_owner(owner) ||
                            (state.enabled() && !lease.owned_by(owner))) {
                            response = rm::android::json_rpc_error(
                                *request, -32001, "ink session is owned elsewhere");
                        } else {
                            disable_session();
                            response = rm::android::json_rpc_result(
                                *request, "{\"enabled\":false}");
                        }
                    } else if (request->method == "ink.frameCommit") {
                        const auto owner =
                            rm::android::json_string_field(raw, "owner").value_or("legacy");
                        const auto sample_time =
                            rm::android::json_integer_field(raw, "sampleTimeNs").value_or(0);
                        const auto frame_ready =
                            rm::android::json_integer_field(raw, "frameReadyTimeNs").value_or(0);
                        const auto draw_duration =
                            rm::android::json_integer_field(raw, "drawDurationNs").value_or(0);
                        const auto samples =
                            rm::android::json_integer_field(raw, "samples").value_or(0);
                        if (!state.enabled() || !explicit_frame_commits ||
                            !valid_owner(owner) || !lease.owned_by(owner) || sample_time <= 0 ||
                            frame_ready <= 0 || frame_ready < sample_time ||
                            draw_duration < 0 || draw_duration > 5'000'000'000LL ||
                            samples < 0 || samples > UINT32_MAX) {
                            response = rm::android::json_rpc_error(
                                *request, -32602, "invalid or unavailable ink frame commit");
                        } else {
                            auto commit = make_event(
                                rm::android::InkEventKind::frame_commit,
                                static_cast<std::uint64_t>(sample_time),
                                static_cast<std::uint64_t>(frame_ready));
                            commit.duration_ns = static_cast<std::uint64_t>(draw_duration);
                            commit.detail = static_cast<std::uint32_t>(samples);
                            static_cast<void>(::send(render_fd, &commit, sizeof(commit),
                                                     MSG_NOSIGNAL));
                            response = rm::android::json_rpc_result(
                                *request, "{\"committed\":true}");
                        }
                    } else response = rm::android::json_rpc_error(*request, -32601, "method not found");
                } else response = rm::android::json_rpc_error(invalid, -32700, "empty request");
                const auto written = ::write(client, response.data(), response.size());
                if (written < 0)
                    std::cerr << "ink control response: " << std::strerror(errno) << '\n';
                ::close(client);
            }
        }
        if ((descriptors[0].revents & POLLIN) != 0) {
            std::array<input_event, 32> events{};
            const auto count = ::read(input_fd, events.data(), sizeof(events));
            if (count <= 0) continue;
            const auto event_count = static_cast<std::size_t>(count) / sizeof(input_event);
            for (std::size_t i = 0; i < event_count; ++i) {
                const auto& event = events[i];
                if (event.type == EV_ABS && event.code == ABS_X) raw_x = event.value;
                else if (event.type == EV_ABS && event.code == ABS_Y) raw_y = event.value;
                else if (event.type == EV_ABS && event.code == ABS_PRESSURE)
                    pressure = static_cast<std::uint16_t>(std::clamp(event.value, 0, 4096));
                else if (event.type == EV_KEY && event.code == BTN_TOUCH) touching = event.value != 0;
                else if (event.type == EV_KEY && event.code == BTN_TOOL_RUBBER)
                    eraser = event.value != 0;
                else if (event.type == EV_SYN && event.code == SYN_REPORT) {
                    const auto time = event_ns(event);
                    const auto observed = steady_now_ns();
                    const auto point = transform.map(raw_x, raw_y);
                    const bool render_touching =
                        rm::android::speculative_ink_contact(touching, eraser);
                    if (pen_refresh_enabled) {
                        const auto action = pen_refresh_gesture.update(touching, point, time);
                        if (action == rm::android::PenRefreshGestureAction::refresh) {
                            const auto refresh = make_event(
                                rm::android::InkEventKind::panel_refresh, time, observed);
                            static_cast<void>(::send(render_fd, &refresh, sizeof(refresh),
                                                     MSG_NOSIGNAL));
                            power_boost.request();
                            std::cerr << "pen refresh input: short marker tap\n";
                        } else if (action ==
                                   rm::android::PenRefreshGestureAction::open_quick_mode) {
                            power_boost.request();
                            quick_mode.request();
                            std::cerr << "pen refresh input: long marker tap -> E-Ink Center\n";
                        }
                    } else {
                        pen_refresh_gesture.reset();
                    }
                    if (!state.enabled()) {
                        // The marker is always observed so Android keeps its
                        // original stream, but control boundaries must not
                        // recreate an overlay after disable/lease expiry.
                        reported_touching = false;
                        continue;
                    }
                    if (!reported_touching && render_touching) {
                        stroke_sequence = 0;
                        power_boost.request();
                        next_boost_ns = observed + 400'000'000ULL;
                        auto begin = make_event(rm::android::InkEventKind::stroke_begin,
                                                time, observed);
                        begin.rgba = rgba;
                        static_cast<void>(::send(render_fd, &begin, sizeof(begin),
                                                 MSG_NOSIGNAL));
                    }
                    if (touching && observed >= next_boost_ns) {
                        power_boost.request();
                        next_boost_ns = observed + 400'000'000ULL;
                    }
                    const auto segment = state.sample(point, pressure,
                                                      render_touching, time);
                    if (segment) {
                        auto wire = make_event(rm::android::InkEventKind::segment,
                                               segment->event_time_ns, observed);
                        wire.from_x = segment->from.x;
                        wire.from_y = segment->from.y;
                        wire.to_x = segment->to.x;
                        wire.to_y = segment->to.y;
                        wire.pressure = segment->pressure;
                        wire.width_px = segment->width_px;
                        wire.rgba = rgba;
                        wire.detail = ++stroke_sequence;
                        static_cast<void>(::send(render_fd, &wire, sizeof(wire), MSG_NOSIGNAL));
                    }
                    if (reported_touching && !render_touching) {
                        auto end = make_event(rm::android::InkEventKind::stroke_end,
                                              time, observed);
                        end.rgba = rgba;
                        end.detail = stroke_sequence;
                        static_cast<void>(::send(render_fd, &end, sizeof(end), MSG_NOSIGNAL));
                        next_boost_ns = 0;
                    }
                    if (!touching) next_boost_ns = 0;
                    reported_touching = render_touching;
                }
            }
        }
    }
    if (exclusive_marker.held() && !exclusive_marker.release())
        std::cerr << "pen refresh final marker release: " << std::strerror(errno) << '\n';
    static_cast<void>(write_pen_refresh_state(options.pen_refresh_state, false));
    ::close(render_fd); ::close(control_fd); ::close(input_fd);
    ::unlink(options.control.c_str());
    return 1;
}
