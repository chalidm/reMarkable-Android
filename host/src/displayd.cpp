// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "display_backend.hpp"
#include "rm_android/activity_refresh.hpp"
#include "rm_android/control_auth.hpp"
#include "rm_android/display_policy.hpp"
#include "rm_android/display_snapshot.hpp"
#include "rm_android/deferred_activity.hpp"
#include "rm_android/display_tuning.hpp"
#include "rm_android/frame_transport.hpp"
#include "rm_android/finger_feedback.hpp"
#include "rm_android/ink_protocol.hpp"
#include "rm_android/ink_state.hpp"
#include "rm_android/motion_mode.hpp"
#include "rm_android/performance_metrics.hpp"
#include "rm_android/reader_refresh.hpp"
#include "rm_android/settled_refresh.hpp"
#include "rm_android/standby_image.hpp"
#include "rm_android/tile_diff.hpp"
#include "rm_android/touch_gesture.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <sys/signalfd.h>
#include "rm_android/splash_image.hpp"
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <cmath>
#include <sched.h>
#include <linux/input.h>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
std::atomic_bool running{true};
std::atomic_bool refresh_requested{false};
// Set alongside refresh_requested when the request came from outside the frame
// stream (SIGUSR1 from rm-androidd, i.e. the navigation bar's refresh button).
// The flag above is consumed by the next frame the guest sends, which on a
// still screen may be a long time coming - and a button labelled "refresh"
// that does nothing until something else happens to redraw is not a button
// that works. This one is serviced directly.
std::atomic_bool immediate_refresh_requested{false};
// Raw marker contact while the explicit pen-refresh toggle is active.
// Unlike the navbar button, this path has no 120-ms frame-coalescing pause:
// the input edge itself is the requested visual event.
std::atomic_bool input_refresh_requested{false};
// Binary notification-shade endpoints need a different contract from the
// navigation bar's manual refresh button. SystemUI cannot know when all of
// its asynchronous QS/tile/layout frames have crossed the frame broker, so a
// fixed guest-side timer can refresh an intermediate frame and leave the real
// endpoint to a later partial waveform. Each SIGHUP advances this generation;
// the refresh worker coalesces requests and services the newest generation
// only after the actual incoming frame stream has gone quiet.
std::atomic<std::uint64_t> settled_refresh_generation{0};
// A waveform override changed. The panel should show it at once, but the
// cheapest way to apply a mode is to let the guest's next frame carry it, and
// during an app switch that frame is already on its way. So this only records
// *when* the change happened; the worker below waits to see whether a frame
// serves it, and repaints only if the screen turns out to be standing still.
//
// An earlier version repainted the whole panel on every mode change, while
// holding the presentation lock. On each foreground app change that meant a
// 13 MiB copy plus a full-panel waveform in front of every queued frame, which
// stalled SurfaceFlinger badly enough to ANR the system. Hence the caution.
std::atomic<std::uint64_t> mode_changed_at_ns{0};
// A colour profile changes the pixels copied into Quill, rather than only the
// waveform. It therefore owes one whole canonical repaint even when the app
// itself is idle or its next frame damages only a small region.
std::atomic<std::uint64_t> color_changed_at_ns{0};
// Set at startup and by SIGUSR2 from rm-androidd when the E-Ink Center
// changes the per-app waveform override.
std::atomic_bool mode_reload_requested{true};
void stop(int) { running = false; }
void request_refresh(int) { refresh_requested = true; immediate_refresh_requested = true; }
void request_input_refresh() { refresh_requested = true; input_refresh_requested = true; }
void request_settled_refresh(int) {
    settled_refresh_generation.fetch_add(1, std::memory_order_release);
}
void request_mode_reload(int) { mode_reload_requested = true; }

// Shared between the main present loop and the touch-reader thread.
// transient_override carries the tap-hold-slide quick mode;
// last_touch_ns is the steady-clock time of the most recent touch, used for
// the post-action update delay. The remaining atomics publish the
// primary-finger drag state directly to latest-frame admission.
std::atomic<int> transient_override{static_cast<int>(rm::android::PolicyOverride::automatic)};
// Base per-app output contract, mirrored outside present_mutex so the
// latency-critical predictive-ink thread cannot block on frame admission just
// to decide whether a coloured pen sample must be flattened.
std::atomic_bool selected_monochrome_output{false};
std::atomic<std::uint64_t> last_touch_ns{0};
std::atomic<std::uint64_t> touch_drag_started_ns{0};
std::atomic_bool touch_finger_down{false};
std::atomic_bool touch_drag_active{false};
// Crossing drag slop delegates the interaction to MotionMode. Ordinary taps
// are deliberately not activity boundaries: an in-app options overlay can
// temporarily hide its renderer, and cleaning that transitional buffer
// blanks the overlay. Guest task-stack activity edges identify real in-app
// navigation instead.
std::atomic<std::uint64_t> activity_drag_started_ns{0};
// A tap alone still cannot re-arm a cleanup: transient sheets often keep the
// same Activity. It becomes semantic only when Android also reports a new
// same-package top component. Publishing at lift excludes drags, which are
// owned by MotionMode.
std::atomic<std::uint64_t> activity_tap_generation{0};
// Every ordinary primary-finger contact gets a reader epoch at touch-down.
// Unlike the panel cancellation epoch below this includes both taps and
// drags, allowing a reader's loading burst to be counted once for either page
// gesture while still leaving automatic page turns to the time-gap fallback.
std::atomic<std::uint64_t> reader_interaction_generation{0};
// Monotonic interaction epoch shared by the read-only host touch observer,
// frame admission and the panel owner. Publishing a new epoch at drag slop
// crossing cancels pending quality work before Android has produced another
// frame, closing the old admission-time cancellation race.
std::atomic<std::uint64_t> interaction_generation{0};
std::mutex tuning_mutex;
rm::android::DisplayTuning tuning;

std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Keep the host payload independent of libsystemd while still giving the
// service manager an exact readiness boundary. Type=simple used to mark
// displayd active before Quill, the frame broker and the ink broker were
// initialized; gpu-prepare could consequently race that partial state and
// select the software renderer for the entire Android boot.
bool notify_service_manager(std::string_view message, std::string& error) {
    const char* notify_socket = std::getenv("NOTIFY_SOCKET");
    if (notify_socket == nullptr || *notify_socket == '\0') return true;
    const std::string_view path(notify_socket);
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "systemd notify socket path is too long";
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("systemd notify socket: ") + std::strerror(errno);
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    socklen_t address_size{};
    if (path.front() == '@') {
        // systemd spells an abstract Unix address with '@'; the kernel expects
        // the leading byte to be NUL and no trailing terminator in the length.
        address.sun_path[0] = '\0';
        std::memcpy(address.sun_path + 1, path.data() + 1, path.size() - 1);
        address_size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
    } else {
        std::memcpy(address.sun_path, path.data(), path.size());
        address.sun_path[path.size()] = '\0';
        address_size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                              path.size() + 1);
    }
    const auto sent = ::sendto(fd, message.data(), message.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr*>(&address), address_size);
    const int send_error = errno;
    ::close(fd);
    if (sent != static_cast<ssize_t>(message.size())) {
        error = std::string("systemd readiness notification: ") +
                std::strerror(send_error);
        return false;
    }
    return true;
}

bool write_runtime_marker_atomic(const std::string& path, std::string& error) {
    const std::string temporary = path + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                          0600);
    if (fd < 0) {
        error = std::string("cannot create runtime marker: ") + std::strerror(errno);
        return false;
    }
    constexpr std::string_view content{"ready\n"};
    const bool written = ::write(fd, content.data(), content.size()) ==
        static_cast<ssize_t>(content.size());
    const int saved = errno;
    ::close(fd);
    if (!written || ::rename(temporary.c_str(), path.c_str()) < 0) {
        const int rename_error = written ? errno : saved;
        static_cast<void>(::unlink(temporary.c_str()));
        error = std::string("cannot publish runtime marker: ") +
            std::strerror(rename_error);
        return false;
    }
    return true;
}

struct Options {
    std::string socket{"/run/remarkable-android-guest/frame.sock"};
    // Read-only RGB565 crop service for platform components which need the
    // already-canonical scene without asking SurfaceFlinger to allocate and
    // retain another HardwareBuffer. Empty derives beside --socket.
    std::string snapshot_socket;
    std::string backend{"sim"};
    std::string output{"/tmp/rm-android-display"};
    std::string quill_library{"libquill.so"};
    std::string pid_file{"/run/remarkable-android/displayd.pid"};
    std::string ink_socket{"/run/remarkable-android/ink-render.sock"};
    std::string mode_file{"/run/remarkable-android-guest/display-mode"};
    std::string color_file{"/run/remarkable-android/display-color-adjustment"};
    std::string tuning_file{"/run/remarkable-android/display-tuning"};
    std::string touch_device{"/dev/remarkable-touch"};
    // Standby artwork: e-ink keeps showing whatever was last written, so the
    // panel is deliberately overwritten with this image when the guest blanks.
    // The selected image is persistent user state. /var/lib has a volatile
    // runtime upper layer on this host, so only the packaged transparent
    // fallback belongs there.
    std::string standby_image{
        "/home/root/.local/share/remarkable-android/standby.raw"};
    // Transparent RGBA8888 overlay composited inside the backend over the
    // last frame successfully submitted to the panel, so a guest screen-off
    // buffer cannot black out the retained page.
    std::string standby_overlay{"/var/lib/remarkable-android/standby-overlay.rgba"};
    std::string standby_request{"/run/remarkable-android/standby-request"};
    // Created synchronously by the Move host-control broker at Android's
    // native interactive-off edge. Ferrari never creates or consumes it.
    std::string standby_freeze{
        "/run/remarkable-android/standby-base-frozen"};
    // Quill's full-colour submission returns before the panel has finished
    // settling.  Keep its event loop alive for this post-submit interval
    // before acknowledging the sleep coordinator, which is allowed to stop
    // displayd as soon as the acknowledgement arrives.
    std::chrono::milliseconds standby_settle{2500};
    // quill_wait_idle provides the physical completion boundary. Keep only a
    // short owner handoff guard before admitting a queued partial update.
    std::chrono::milliseconds color_full_settle{50};
    // The binary notification shade asks for a terminal full refresh after it
    // has committed its endpoint. Wait for this much *host-observed frame
    // quiet*, not an arbitrary delay measured in SystemUI, before capturing
    // and refreshing the canonical frame.
    std::chrono::milliseconds settled_refresh_quiet{600};
    // androidd atomically replaces this descriptor before waking us with
    // SIGHUP. A missing/stale descriptor preserves SIGHUP's legacy meaning:
    // a settled full-panel refresh.
    std::string settled_refresh_request{
        "/run/remarkable-android/settled-refresh-request"};
    // Session handoff acknowledgement. The session broker creates the flag
    // before it starts or stops this daemon; the frame is painted from inside
    // this already-initialized Quill session, so it costs one decode and one
    // swap instead of a second process paying the vendor's 3.3 s startup - and
    // it keeps the panel single-owner throughout (docs/SESSION_SWITCH.md).
    std::string transition_image{"/usr/share/remarkable-android/session-switching.jpg"};
    std::string transition_flag{"/run/rm-session/switching-frame"};
    // A single stable frame covers Android's first-boot package/provisioning
    // work. The startup gate owns no timer: it is released only after the
    // guest reports a loaded Home and displayd receives one fresh exact frame.
    std::string startup_image{"/usr/share/remarkable-android/android-starting.jpg"};
    std::string startup_gate_active{
        "/run/remarkable-android/startup-gate-active"};
    std::string startup_ready_request{
        "/run/remarkable-android/ui-ready-request"};
    std::string startup_ready{"/run/remarkable-android/ui-ready"};
    std::chrono::milliseconds startup_quiet{800};
    std::string metrics_file{"/run/remarkable-android/display-metrics.json"};
    // gpu-prepare admits exactly one etnaviv render node and leaves the stock
    // primary node with imx-drm. displayd is a host service, so it opens the
    // real render node: /run is mounted nodev and its curated character-device
    // replica is intentionally usable only after runc bind-mounts it into the
    // guest's /dev. FrameServer independently verifies the driver is etnaviv.
    std::string direct_render_node{"/dev/dri/renderD128"};
    unsigned socket_uid{0};
    // Android's composer HAL runs with AID_GRAPHICS as its primary group.
    unsigned socket_gid{1003};
    std::uint64_t max_frames{};
    bool write_frames{};
};

void usage(const char* name) {
    std::cerr << "Usage: " << name
              << " [--socket PATH] [--backend sim|quill] [--output DIR]"
                 " [--snapshot-socket PATH]"
                 " [--quill-library PATH] [--color-full-settle-ms N]"
                 " [--color-file PATH]"
                 " [--settled-refresh-quiet-ms N]"
                 " [--settled-refresh-request PATH]"
                 " [--startup-image PATH] [--startup-gate-active PATH]"
                 " [--startup-ready-request PATH] [--startup-ready PATH]"
                 " [--startup-quiet-ms N]"
                 " [--standby-settle-ms N]"
                 " [--standby-freeze PATH]"
                 " [--write-frames] [--max-frames N]\n";
}

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto value = [&](std::string& target) {
            if (++i >= argc) return false;
            target = argv[i];
            return true;
        };
        if (argument == "--socket") { if (!value(options.socket)) return false; }
        else if (argument == "--snapshot-socket") {
            if (!value(options.snapshot_socket)) return false;
        }
        else if (argument == "--backend") { if (!value(options.backend)) return false; }
        else if (argument == "--output") { if (!value(options.output)) return false; }
        else if (argument == "--quill-library") { if (!value(options.quill_library)) return false; }
        else if (argument == "--pid-file") { if (!value(options.pid_file)) return false; }
        else if (argument == "--ink-socket") { if (!value(options.ink_socket)) return false; }
        else if (argument == "--mode-file") { if (!value(options.mode_file)) return false; }
        else if (argument == "--color-file") { if (!value(options.color_file)) return false; }
        else if (argument == "--settled-refresh-request") {
            if (!value(options.settled_refresh_request)) return false;
        }
        else if (argument == "--tuning-file") { if (!value(options.tuning_file)) return false; }
        else if (argument == "--touch-device") { if (!value(options.touch_device)) return false; }
        else if (argument == "--standby-image") { if (!value(options.standby_image)) return false; }
        else if (argument == "--standby-overlay") {
            if (!value(options.standby_overlay)) return false;
        }
        else if (argument == "--standby-request") { if (!value(options.standby_request)) return false; }
        else if (argument == "--standby-freeze") {
            if (!value(options.standby_freeze)) return false;
        }
        else if (argument == "--color-full-settle-ms") {
            if (++i >= argc) return false;
            char* end{};
            errno = 0;
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' || parsed > 30'000UL)
                return false;
            options.color_full_settle = std::chrono::milliseconds(parsed);
        }
        else if (argument == "--settled-refresh-quiet-ms") {
            if (++i >= argc) return false;
            char* end{};
            errno = 0;
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' || parsed > 30'000UL)
                return false;
            options.settled_refresh_quiet = std::chrono::milliseconds(parsed);
        }
        else if (argument == "--standby-settle-ms") {
            if (++i >= argc) return false;
            char* end{};
            errno = 0;
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' || parsed > 30'000UL)
                return false;
            options.standby_settle = std::chrono::milliseconds(parsed);
        }
        else if (argument == "--transition-image") { if (!value(options.transition_image)) return false; }
        else if (argument == "--transition-flag") { if (!value(options.transition_flag)) return false; }
        else if (argument == "--startup-image") { if (!value(options.startup_image)) return false; }
        else if (argument == "--startup-gate-active") {
            if (!value(options.startup_gate_active)) return false;
        }
        else if (argument == "--startup-ready-request") {
            if (!value(options.startup_ready_request)) return false;
        }
        else if (argument == "--startup-ready") {
            if (!value(options.startup_ready)) return false;
        }
        else if (argument == "--startup-quiet-ms") {
            if (++i >= argc) return false;
            char* end{};
            errno = 0;
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' ||
                parsed < 100UL || parsed > 10'000UL)
                return false;
            options.startup_quiet = std::chrono::milliseconds(parsed);
        }
        else if (argument == "--metrics-file") { if (!value(options.metrics_file)) return false; }
        else if (argument == "--direct-render-node") {
            if (!value(options.direct_render_node)) return false;
        }
        else if (argument == "--socket-uid" || argument == "--socket-gid") {
            if (++i >= argc) return false;
            char* end{};
            const auto parsed = std::strtoul(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0') return false;
            if (argument == "--socket-uid") options.socket_uid = static_cast<unsigned>(parsed);
            else options.socket_gid = static_cast<unsigned>(parsed);
        }
        else if (argument == "--write-frames") options.write_frames = true;
        else if (argument == "--max-frames") {
            if (++i >= argc) return false;
            char* end{};
            options.max_frames = std::strtoull(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0') return false;
        } else return false;
    }
    return options.backend == "sim" || options.backend == "quill";
}

class DeferredRefresher {
public:
    // The requalify is a full present, not a waveform-only refresh: mono
    // updates flatten the panel buffer to luminance on copy-in, so the settled
    // colour pixels have to come back from the differ's pristine frame. The
    // renderer owns that re-present (and the locking it needs).
    using Renderer = std::function<void(std::vector<rm::android::Rect>,
                                        rm::android::UpdateMode, std::uint64_t,
                                        bool, bool)>;
    struct Pending {
        std::vector<rm::android::Rect> damage;
        rm::android::UpdateMode mode;
        bool motion_terminal{};
        bool wait_for_panel_quiet{};
    };
    explicit DeferredRefresher(Renderer renderer)
        : renderer_(std::move(renderer)), worker_([this] { run(); }) {}
    ~DeferredRefresher() { stop(); }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            pending_.reset();
            ++generation_;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
    DeferredRefresher(const DeferredRefresher&) = delete;
    DeferredRefresher& operator=(const DeferredRefresher&) = delete;

    void schedule(std::vector<rm::android::Rect> damage, rm::android::UpdateMode mode,
                  std::uint64_t sequence, std::uint64_t delay_ns,
                  bool motion_terminal = false,
                  bool wait_for_panel_quiet = false) {
        std::lock_guard lock(mutex_);
        if (pending_) {
            damage.insert(damage.end(), pending_->damage.begin(), pending_->damage.end());
            damage = rm::android::normalize_damage(damage);
            if (pending_->mode == rm::android::UpdateMode::color_full ||
                mode == rm::android::UpdateMode::color_full)
                mode = rm::android::UpdateMode::color_full;
            else if (pending_->mode == rm::android::UpdateMode::color ||
                     mode == rm::android::UpdateMode::color)
                mode = rm::android::UpdateMode::color;
            motion_terminal = motion_terminal || pending_->motion_terminal;
            wait_for_panel_quiet = wait_for_panel_quiet ||
                pending_->wait_for_panel_quiet;
        }
        pending_ = Job{std::move(damage), mode, sequence,
                       std::chrono::steady_clock::now() + std::chrono::nanoseconds(delay_ns),
                       ++generation_, motion_terminal, wait_for_panel_quiet};
        changed_.notify_all();
    }

    void cancel() {
        std::lock_guard lock(mutex_);
        pending_.reset();
        ++generation_;
        changed_.notify_all();
    }

    // The activity policy returns an absolute deadline, or no deadline while
    // a contact remains down. Input events wake the worker to re-evaluate it;
    // no veto ever turns into an additive polling delay.
    void set_activity_hold(
        std::function<rm::android::DeferredActivityHold(bool)> policy) {
        std::lock_guard lock(mutex_);
        activity_hold_ = std::move(policy);
        ++activity_generation_;
        changed_.notify_all();
    }

    void notify_activity_changed() {
        std::lock_guard lock(mutex_);
        ++activity_generation_;
        changed_.notify_all();
    }

    // A direct present supersedes the pending requalify, but must not discard
    // it: the pending damage covers pixels the interaction flattened to mono,
    // and dropping them left the panel grey until unrelated updates happened
    // to rewrite the same tiles. The caller merges this into its own present.
    [[nodiscard]] std::optional<Pending> cancel_and_take() {
        std::lock_guard lock(mutex_);
        std::optional<Pending> taken;
        if (pending_) {
            taken = Pending{std::move(pending_->damage), pending_->mode,
                            pending_->motion_terminal,
                            pending_->wait_for_panel_quiet};
        }
        pending_.reset();
        ++generation_;
        changed_.notify_all();
        return taken;
    }

    // A terminal whole-panel clean must not overtake a delayed quality pass.
    // `pending_` alone is insufficient: the worker drops the job from that
    // slot before it blocks on displayd's presentation mutex. Expose both
    // states so the clean can wait until the renderer has really returned.
    [[nodiscard]] bool active() {
        std::lock_guard lock(mutex_);
        return pending_.has_value() || rendering_;
    }

private:
    struct Job {
        std::vector<rm::android::Rect> damage;
        rm::android::UpdateMode mode;
        std::uint64_t sequence;
        std::chrono::steady_clock::time_point due;
        std::uint64_t generation;
        bool motion_terminal{};
        bool wait_for_panel_quiet{};
    };

    void run() {
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            changed_.wait(lock, [&] { return stopping_ || pending_.has_value(); });
            if (stopping_) break;
            const auto generation = pending_->generation;
            const auto activity_generation = activity_generation_;
            const auto due = pending_->due;
            const auto changed = [&] {
                return stopping_ || !pending_ ||
                       pending_->generation != generation ||
                       activity_generation_ != activity_generation;
            };
            if (std::chrono::steady_clock::now() < due &&
                changed_.wait_until(lock, due, changed))
                continue;
            const auto hold = activity_hold_
                ? activity_hold_(pending_->wait_for_panel_quiet)
                : rm::android::DeferredActivityHold{};
            if (hold.held) {
                if (hold.release_ns) {
                    const auto release = std::chrono::steady_clock::time_point(
                        std::chrono::nanoseconds(*hold.release_ns));
                    if (std::chrono::steady_clock::now() < release)
                        static_cast<void>(changed_.wait_until(lock, release, changed));
                } else {
                    changed_.wait(lock, changed);
                }
                continue;
            }
            Job job = std::move(*pending_);
            pending_.reset();
            rendering_ = true;
            lock.unlock();
            renderer_(std::move(job.damage), job.mode, job.sequence,
                      job.motion_terminal, job.wait_for_panel_quiet);
            lock.lock();
            rendering_ = false;
            changed_.notify_all();
        }
    }

    Renderer renderer_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Job> pending_;
    std::uint64_t generation_{};
    bool rendering_{};
    bool stopping_{};
    std::function<rm::android::DeferredActivityHold(bool)> activity_hold_;
    std::uint64_t activity_generation_{};
    std::thread worker_;
};

// Post-action update delay. When enabled, frames that arrive within
// the configured window after a touch are copied here instead of being pushed
// to the panel, so the intermediate animation frames are skipped. Whichever
// comes first wins: a fresh frame after the window (rendered directly by the
// main loop, which cancels the pending copy) or this timer firing (renders the
// last stored frame so the settled screen still appears if the guest stops
// presenting). The stored epoch lets the renderer drop a copy that a newer
// frame already superseded.
class DeferredPresenter {
public:
    using Renderer = std::function<void(std::span<const std::byte>, std::uint64_t sequence,
                                        std::uint64_t timestamp_ns, std::uint32_t content_hints,
                                        rm::android::PixelFormat format,
                                        std::uint32_t source_stride,
                                        std::span<const rm::android::Rect> damage,
                                        std::uint32_t present_flags,
                                        std::uint64_t acquire_wait_ns,
                                        std::uint64_t guest_copy_ns,
                                        std::uint64_t epoch_at_schedule)>;
    explicit DeferredPresenter(Renderer renderer)
        : renderer_(std::move(renderer)), worker_([this] { run(); }) {}
    ~DeferredPresenter() { stop(); }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            pending_.reset();
            ++generation_;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
    DeferredPresenter(const DeferredPresenter&) = delete;
    DeferredPresenter& operator=(const DeferredPresenter&) = delete;

    void schedule(std::span<const std::byte> frame,
                  std::span<const rm::android::Rect> damage,
                  std::uint64_t sequence, std::uint64_t timestamp_ns,
                  std::uint32_t content_hints, rm::android::PixelFormat format,
                  std::uint32_t source_stride,
                  std::uint32_t present_flags, std::uint64_t acquire_wait_ns,
                  std::uint64_t guest_copy_ns, std::uint64_t delay_ns,
                  std::uint64_t epoch) {
        store(frame, damage, sequence, timestamp_ns, content_hints, format,
              source_stride, present_flags, acquire_wait_ns, guest_copy_ns,
              std::chrono::steady_clock::now() + std::chrono::nanoseconds(delay_ns), epoch);
    }

    // Stroke arbitration uses the same latest-wins frame copy but deliberately
    // gives it no deadline while the pen is down. The ink thread releases it
    // after an explicit app watermark or a bounded post-lift fallback.
    void hold(std::span<const std::byte> frame,
              std::span<const rm::android::Rect> damage,
              std::uint64_t sequence, std::uint64_t timestamp_ns,
              std::uint32_t content_hints, rm::android::PixelFormat format,
              std::uint32_t source_stride,
              std::uint32_t present_flags, std::uint64_t acquire_wait_ns,
              std::uint64_t guest_copy_ns, std::uint64_t epoch) {
        store(frame, damage, sequence, timestamp_ns, content_hints, format,
              source_stride, present_flags, acquire_wait_ns, guest_copy_ns,
              std::nullopt, epoch);
    }

    // If Android produced no frame at all during a stroke, there is otherwise
    // nothing for release_after() to wake and the speculative pixels could sit
    // on glass indefinitely. Seed a latest-wins job from displayd's canonical
    // app frame only when no real held frame exists.
    void ensure_fallback(std::span<const std::byte> frame,
                         std::span<const rm::android::Rect> damage,
                         std::uint64_t sequence, std::uint64_t timestamp_ns,
                         std::uint32_t content_hints,
                         rm::android::PixelFormat format,
                         std::uint64_t delay_ns, std::uint64_t epoch) {
        if (frame.size() < frame_bytes(rm::android::PixelFormat::xrgb8888)) return;
        std::lock_guard lock(mutex_);
        if (pending_) return;
        const auto index = rendering_index_ == 0 ? 1U : 0U;
        buffers_[index].resize(frame_bytes(rm::android::PixelFormat::xrgb8888));
        copy_damage(buffers_[index], rm::android::kDisplayStride, frame,
                    rm::android::kDisplayStride, rm::android::kBytesPerPixel, {});
        auto normalized = rm::android::normalize_damage(damage);
        pending_ = Job{index, std::move(normalized), sequence, timestamp_ns,
                       content_hints, format, rm::android::kDisplayStride,
                       rm::android::present_flag_none,
                       0, 0,
                       std::chrono::steady_clock::now() +
                           std::chrono::nanoseconds(delay_ns),
                       epoch, ++generation_};
        changed_.notify_all();
    }

    void pause() {
        std::lock_guard lock(mutex_);
        if (!pending_ || !pending_->due) return;
        pending_->due.reset();
        pending_->generation = ++generation_;
        changed_.notify_all();
    }

    void release_after(std::uint64_t delay_ns) {
        std::lock_guard lock(mutex_);
        if (!pending_) return;
        const auto due = std::chrono::steady_clock::now() +
                         std::chrono::nanoseconds(delay_ns);
        if (!pending_->due || due < *pending_->due) pending_->due = due;
        pending_->generation = ++generation_;
        changed_.notify_all();
    }

    // Cheap query used to skip fallback seeding: computing the overlay damage
    // and copying a canonical frame is pointless when a real held frame is
    // already queued, and doing it at every pen-up cost a present-lock
    // acquisition plus work proportional to the strokes written so far.
    [[nodiscard]] bool has_pending() {
        std::lock_guard lock(mutex_);
        return pending_.has_value();
    }

    // See DeferredRefresher::active(). `rendering_index_` stays set while the
    // popped callback is waiting for or executing under present_mutex.
    [[nodiscard]] bool active() {
        std::lock_guard lock(mutex_);
        return pending_.has_value() || rendering_index_ >= 0;
    }

    // Same absolute, event-driven activity gate as DeferredRefresher.
    void set_activity_hold(
        std::function<rm::android::DeferredActivityHold()> policy) {
        std::lock_guard lock(mutex_);
        activity_hold_ = std::move(policy);
        ++activity_generation_;
        changed_.notify_all();
    }

    void notify_activity_changed() {
        std::lock_guard lock(mutex_);
        ++activity_generation_;
        changed_.notify_all();
    }

    [[nodiscard]] bool release_if_committed(std::uint64_t minimum_frame_time_ns,
                                            bool require_commit_hint) {
        std::lock_guard lock(mutex_);
        if (!pending_ || pending_->timestamp_ns < minimum_frame_time_ns ||
            (require_commit_hint &&
             (pending_->content_hints & rm::android::hint_stroke_committed) == 0))
            return false;
        pending_->due = std::chrono::steady_clock::now();
        pending_->generation = ++generation_;
        changed_.notify_all();
        return true;
    }

private:
    void store(std::span<const std::byte> frame,
               std::span<const rm::android::Rect> damage,
               std::uint64_t sequence, std::uint64_t timestamp_ns,
               std::uint32_t content_hints, rm::android::PixelFormat format,
               std::uint32_t source_stride,
               std::uint32_t present_flags, std::uint64_t acquire_wait_ns,
               std::uint64_t guest_copy_ns,
               std::optional<std::chrono::steady_clock::time_point> due,
               std::uint64_t epoch) {
        const auto pixel_bytes = rm::android::bytes_per_pixel(format);
        const auto destination_stride =
            rm::android::packed_row_stride(rm::android::kDisplayWidth, format);
        if (!rm::android::supported_pixel_format(format) ||
            source_stride < destination_stride ||
            frame.size() < static_cast<std::size_t>(source_stride) *
                               rm::android::kDisplayHeight)
            return;
        std::lock_guard lock(mutex_);
        const bool reuse_pending = pending_.has_value() && pending_->format == format;
        std::size_t index;
        if (reuse_pending) {
            index = pending_->buffer_index;
            copy_damage(buffers_[index], destination_stride, frame, source_stride,
                        pixel_bytes, damage);
        } else {
            index = rendering_index_ == 0 ? 1U : 0U;
            buffers_[index].resize(frame_bytes(format));
            copy_damage(buffers_[index], destination_stride, frame, source_stride,
                        pixel_bytes, {});
        }
        std::vector<rm::android::Rect> accumulated;
        // Even when the pixel format changes and a fresh full-frame copy is
        // required, retain every skipped region as a differ candidate. Those
        // pixels may have changed during an earlier held frame and still need
        // to reach the panel.
        if (pending_) accumulated = pending_->damage;
        if (damage.empty()) {
            accumulated = {{0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                            static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
        } else {
            accumulated.insert(accumulated.end(), damage.begin(), damage.end());
            accumulated = rm::android::normalize_damage(accumulated);
        }
        // A delayed frame is now owned by this host buffer, even when the
        // packet which supplied it used the direct DMA-BUF transport. Do not
        // attribute its later presentation to a live direct mapping.
        const auto stored_flags = present_flags &
            ~static_cast<std::uint32_t>(rm::android::present_flag_direct_fd);
        pending_ = Job{index, std::move(accumulated), sequence, timestamp_ns, content_hints,
                       format, destination_stride, stored_flags, acquire_wait_ns,
                       guest_copy_ns, due, epoch, ++generation_};
        changed_.notify_all();
    }

public:

    void cancel() {
        static_cast<void>(cancel_and_take_damage());
    }

    [[nodiscard]] std::vector<rm::android::Rect> cancel_and_take_damage() {
        std::lock_guard lock(mutex_);
        std::vector<rm::android::Rect> damage;
        if (pending_) damage = std::move(pending_->damage);
        pending_.reset();
        ++generation_;
        changed_.notify_all();
        return damage;
    }

private:
    static constexpr std::size_t frame_bytes(rm::android::PixelFormat format) {
        return static_cast<std::size_t>(
                   rm::android::packed_row_stride(rm::android::kDisplayWidth, format)) *
               rm::android::kDisplayHeight;
    }

    static void copy_damage(std::span<std::byte> destination,
                            std::uint32_t destination_stride,
                            std::span<const std::byte> source,
                            std::uint32_t source_stride,
                            std::uint32_t pixel_bytes,
                            std::span<const rm::android::Rect> damage) {
        if (damage.empty()) {
            for (std::uint32_t y = 0; y < rm::android::kDisplayHeight; ++y) {
                const auto destination_offset =
                    static_cast<std::size_t>(y) * destination_stride;
                const auto source_offset = static_cast<std::size_t>(y) * source_stride;
                std::memcpy(destination.data() + destination_offset,
                            source.data() + source_offset,
                            static_cast<std::size_t>(rm::android::kDisplayWidth) *
                                pixel_bytes);
            }
            return;
        }
        for (const auto& candidate : damage) {
            const auto rect = candidate.clipped(rm::android::kDisplayWidth,
                                                rm::android::kDisplayHeight);
            for (std::int32_t y = rect.y; y < rect.y + rect.height; ++y) {
                const auto destination_offset =
                    static_cast<std::size_t>(y) * destination_stride +
                    static_cast<std::size_t>(rect.x) * pixel_bytes;
                const auto source_offset = static_cast<std::size_t>(y) * source_stride +
                    static_cast<std::size_t>(rect.x) * pixel_bytes;
                std::memcpy(destination.data() + destination_offset,
                            source.data() + source_offset,
                            static_cast<std::size_t>(rect.width) *
                                pixel_bytes);
            }
        }
    }

    struct Job {
        std::size_t buffer_index;
        std::vector<rm::android::Rect> damage;
        std::uint64_t sequence;
        std::uint64_t timestamp_ns;
        std::uint32_t content_hints;
        rm::android::PixelFormat format;
        std::uint32_t source_stride;
        std::uint32_t present_flags;
        std::uint64_t acquire_wait_ns;
        std::uint64_t guest_copy_ns;
        std::optional<std::chrono::steady_clock::time_point> due;
        std::uint64_t epoch;
        std::uint64_t generation;
    };

    void run() {
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            changed_.wait(lock, [&] {
                return stopping_ || (pending_.has_value() && pending_->due.has_value());
            });
            if (stopping_) break;
            const auto generation = pending_->generation;
            const auto activity_generation = activity_generation_;
            const auto due = *pending_->due;
            const auto changed = [&] {
                return stopping_ || !pending_ || !pending_->due ||
                       pending_->generation != generation ||
                       activity_generation_ != activity_generation;
            };
            if (std::chrono::steady_clock::now() < due &&
                changed_.wait_until(lock, due, changed))
                continue;
            const auto hold = activity_hold_
                ? activity_hold_() : rm::android::DeferredActivityHold{};
            if (hold.held) {
                if (hold.release_ns) {
                    const auto release = std::chrono::steady_clock::time_point(
                        std::chrono::nanoseconds(*hold.release_ns));
                    if (std::chrono::steady_clock::now() < release)
                        static_cast<void>(changed_.wait_until(lock, release, changed));
                } else {
                    changed_.wait(lock, changed);
                }
                continue;
            }
            Job job = std::move(*pending_);
            pending_.reset();
            rendering_index_ = static_cast<int>(job.buffer_index);
            lock.unlock();
            renderer_(buffers_[job.buffer_index], job.sequence, job.timestamp_ns,
                      job.content_hints, job.format, job.source_stride, job.damage,
                      job.present_flags,
                      job.acquire_wait_ns, job.guest_copy_ns, job.epoch);
            lock.lock();
            rendering_index_ = -1;
        }
    }

    Renderer renderer_;
    std::array<std::vector<std::byte>, 2> buffers_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Job> pending_;
    std::uint64_t generation_{};
    int rendering_index_{-1};
    bool stopping_{};
    std::function<rm::android::DeferredActivityHold()> activity_hold_;
    std::uint64_t activity_generation_{};
    std::thread worker_;
};
}

int main(int argc, char** argv) {
    const auto process_started = std::chrono::steady_clock::now();
    const auto log_startup_phase = [&](const char* phase) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - process_started).count();
        std::cerr << "displayd-startup: phase=" << phase << " elapsed_ms=" << elapsed << '\n';
    };
    Options options;
    if (!parse(argc, argv, options)) { usage(argv[0]); return 2; }
    if (options.snapshot_socket.empty()) {
        options.snapshot_socket =
            (std::filesystem::path(options.socket).parent_path() /
             "display-snapshot.sock").string();
    }
    log_startup_phase("process-ready");

    // Block every process-directed signal in every thread, including this one,
    // and read them from a signalfd instead of a handler. Handlers cannot be
    // trusted here: the vendor Quill library installs its own SIGTERM handler
    // while quill_init runs, replacing whatever the daemon installed, so the
    // shutdown request was consumed by vendor code and the main loop polled on
    // forever until systemd's SIGKILL. A signal
    // blocked in every thread is never delivered to any handler at all; it
    // stays pending and is read here as data.
    sigset_t handled_signals;
    ::sigemptyset(&handled_signals);
    ::sigaddset(&handled_signals, SIGINT);
    ::sigaddset(&handled_signals, SIGTERM);
    ::sigaddset(&handled_signals, SIGHUP);
    ::sigaddset(&handled_signals, SIGUSR1);
    ::sigaddset(&handled_signals, SIGUSR2);
    const int block_result = ::pthread_sigmask(SIG_BLOCK, &handled_signals, nullptr);
    if (block_result != 0) {
        std::cerr << "cannot block display signals: " << std::strerror(block_result) << '\n';
        return 1;
    }
    const int signal_fd = ::signalfd(-1, &handled_signals, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signal_fd < 0) {
        std::cerr << "cannot open the display signal descriptor: "
                  << std::strerror(errno) << '\n';
        return 1;
    }
    // Drains every pending signal and applies it. Returns false when the
    // daemon has been asked to stop. HUP is a quiescence-gated endpoint
    // refresh; USR1/USR2 keep their meaning for rm-androidd (immediate panel
    // refresh / waveform-override reload).
    const auto drain_signals = [signal_fd]() {
        signalfd_siginfo info{};
        for (;;) {
            const auto count = ::read(signal_fd, &info, sizeof(info));
            if (count != static_cast<ssize_t>(sizeof(info))) break;
            switch (info.ssi_signo) {
                case SIGINT:
                case SIGTERM: stop(0); break;
                case SIGHUP: request_settled_refresh(0); break;
                case SIGUSR1: request_refresh(0); break;
                case SIGUSR2: request_mode_reload(0); break;
                default: break;
            }
        }
        return running.load();
    };

    std::unique_ptr<rm::android::DisplayBackend> backend =
        options.backend == "quill" ? rm::android::make_quill_backend(
                                         options.quill_library,
                                         options.color_full_settle)
                                    : rm::android::make_simulator_backend(options.output,
                                                                          options.write_frames);
    std::string error;
    if (!backend->initialize(error)) { std::cerr << "display backend: " << error << '\n'; return 1; }
    log_startup_phase("backend-initialized");

    // Move alone retains a panel-authoritative standby shadow. Android's
    // native Power HAL creates this latch synchronously before screen-off can
    // publish a black client target. Synchronize it both on directory events
    // and at frame consumption, so scheduler ordering cannot let that black
    // frame replace the frozen base. The compile-time false Ferrari branch is
    // eliminated and its established backend path remains untouched.
    // Once the standby frame has won the panel, it remains authoritative until
    // the matching screen-on clear.  The Move can otherwise deliver one more
    // black/transient SurfaceFlinger target after the standby colour pass; that
    // late frame used to replace the correct image in the short interval before
    // sleepd stopped displayd.
    std::atomic_bool standby_frame_parked{false};
    std::mutex standby_freeze_mutex;
    std::atomic_bool standby_freeze_applied{false};
    const auto sync_standby_freeze = [&] {
        if constexpr (rm::android::kRequiresFrozenStandbyBase) {
            std::lock_guard lock(standby_freeze_mutex);
            std::error_code failure;
            const bool latch_requested = std::filesystem::exists(
                options.standby_freeze, failure);
            if (failure) {
                std::cerr << "standby: cannot inspect Move standby-base latch: "
                          << failure.message() << '\n';
                return;
            }
            // A transient interactive-on notification can remove the native
            // latch while the final standby presentation is still settling.
            // Do not release the frozen panel base until the explicit clear
            // request has also retired the parked standby frame.
            const bool requested = latch_requested ||
                standby_frame_parked.load(std::memory_order_acquire);
            if (requested == standby_freeze_applied) return;
            backend->set_standby_base_frozen(requested);
            standby_freeze_applied = requested;
            if (requested)
                std::cerr << "standby: Move panel base frozen before guest blank\n";
            else
                std::cerr << "standby: Move panel base released after wake\n";
        }
    };
    sync_standby_freeze();

    bool startup_gate_active = false;
    bool startup_exact_repaint_requested = false;
    bool startup_exact_frame_seen = false;
    std::uint64_t startup_exact_frame_seen_ns = 0;
    bool startup_panel_released = false;
    std::optional<std::future<rm::android::StartupPanelResult>> startup_panel_completion;
    std::uint64_t startup_client_generation = 0;
    std::uint64_t startup_release_client_generation = 0;
    std::uint64_t startup_release_content_activity_ns = 0;

    const auto paint_fullscreen_image = [&](const std::string& image_path,
                                             const char* label) -> bool {
        const auto begin = std::chrono::steady_clock::now();
        std::vector<std::byte> frame(static_cast<std::size_t>(rm::android::kDisplayStride) *
                                     rm::android::kDisplayHeight);
        std::string image_error;
        if (!rm::android::render_splash_bgra(
                image_path,
                reinterpret_cast<unsigned char*>(frame.data()),
                static_cast<int>(rm::android::kDisplayStride),
                static_cast<int>(rm::android::kDisplayWidth),
                static_cast<int>(rm::android::kDisplayHeight), image_error)) {
            std::cerr << label << " frame: " << image_error << '\n';
            return false;
        }
        const std::vector<rm::android::Rect> whole{
            {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
             static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
        std::string paint_error;
        if (!backend->update(frame, whole, rm::android::PixelFormat::xrgb8888,
                             rm::android::UpdateMode::color_full, 0, paint_error)) {
            std::cerr << label << " frame: " << paint_error << '\n';
            return false;
        }
        std::cerr << "displayd-" << label << ": painted elapsed_ms="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - begin).count() << '\n';
        return true;
    };

    // Painted on the way in and on the way out of a session handoff. Runs
    // before the frame server exists on entry, and after every worker has been
    // joined on exit, so nothing else can be touching the panel either time.
    const auto paint_transition_frame = [&](const char* when) {
        if (::access(options.transition_flag.c_str(), F_OK) != 0) return;
        if (startup_gate_active) backend->set_output_suppressed(false);
        if (!paint_fullscreen_image(options.transition_image, "transition"))
            std::cerr << "displayd-transition: failed=" << when << '\n';
        // One flag serves one handoff; consuming it here means a crash or a
        // restart cannot leave the panel stuck on the switching artwork.
        ::unlink(options.transition_flag.c_str());
    };

    const auto enter_startup_gate = [&]() -> bool {
        if (startup_gate_active ||
            ::access(options.startup_gate_active.c_str(), F_OK) != 0 ||
            ::access(options.startup_ready.c_str(), F_OK) == 0)
            return true;
        // A session splash may already be on glass; consume its one-use flag
        // without needlessly painting it again immediately before the stable
        // Android-starting frame.
        static_cast<void>(::unlink(options.transition_flag.c_str()));
        static_cast<void>(backend->cancel_pending_latest());
        if (!paint_fullscreen_image(options.startup_image, "startup")) return false;
        backend->set_output_suppressed(true);
        startup_gate_active = true;
        startup_exact_repaint_requested = false;
        startup_exact_frame_seen = false;
        startup_exact_frame_seen_ns = 0;
        startup_panel_released = false;
        std::cerr << "displayd-startup-gate: panel output suppressed behind loading frame\n";
        return true;
    };

    if (!enter_startup_gate()) return 1;
    if (!startup_gate_active) paint_transition_frame("startup");

    rm::android::FrameServer server;
#ifdef RM_DISPLAYD_HOST_TEST
    // Set only on CMake's non-installed host-test executable. Production
    // builds have no environment or command-line override for this policy.
    server.set_expected_peer_uid(::getuid());
#else
    server.set_expected_peer_uid(1000);
#endif
    if (!server.listen_at(options.socket, error)) { std::cerr << "frame server: " << error << '\n'; return 1; }
    if (!server.set_direct_render_node(options.direct_render_node, error)) {
        std::cerr << "frame server: " << error << '\n';
        return 1;
    }
    server.set_wake_fd(signal_fd);
    log_startup_phase("frame-server-listening");
    if (::chown(options.socket.c_str(), static_cast<uid_t>(options.socket_uid),
                static_cast<gid_t>(options.socket_gid)) < 0) {
        std::cerr << "cannot set frame socket ownership\n";
        return 1;
    }
    {
        std::ofstream pid(options.pid_file, std::ios::out | std::ios::trunc);
        pid << ::getpid() << '\n';
        if (!pid) { std::cerr << "cannot write display daemon PID file\n"; return 1; }
    }
    rm::android::TileDiffer differ;
    {
        // The single-read walk is the default; the straight memcmp walk stays
        // reachable for on-device A/B comparison of the two read strategies.
        const char* single_read = std::getenv("RM_DISPLAYD_DIFF_SINGLE_READ");
        if (single_read != nullptr && single_read[0] == '0')
            differ.set_single_read(false);
        // Large scans of the write-combined direct frame are memory-latency
        // bound on one in-order core; extra lanes issue more misses in
        // parallel. Color #6 scans the complete frame on every present, so it
        // is the mode this pays for - the other colour modes keep their scans
        // damage-bounded and stay far below the parallel threshold.
        //
        // Measured on this panel, twelve passes of Kindle page turns, scan
        // p50: 29.8 ms serial, 17.2 ms at two lanes, 15.2 ms at three,
        // 14.3 ms at four. Three is the standard - it takes essentially all
        // of the available gain while leaving a core for the guest. One
        // restores the serial walk byte-for-byte.
        long scan_lanes = RM_ANDROID_DEFAULT_SCAN_LANES;
        const char* configured = std::getenv("RM_DISPLAYD_SCAN_LANES");
        if (configured == nullptr || *configured == '\0')
            configured = std::getenv("RM_ANDROID_CPU_RENDER_LANES");
        if (configured != nullptr && *configured != '\0')
            scan_lanes = std::clamp<long>(std::strtol(configured, nullptr, 10), 1, 4);
        differ.set_scan_lanes(static_cast<std::uint32_t>(scan_lanes));
        std::cerr << "displayd: differ scan lanes=" << scan_lanes << '\n';
    }
    const auto env_unsigned = [](const char* name, unsigned long fallback,
                                 unsigned long minimum, unsigned long maximum) {
        const char* value = std::getenv(name);
        if (value == nullptr) return fallback;
        char* end = nullptr;
        errno = 0;
        const auto parsed = std::strtoul(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0') return fallback;
        return std::clamp(parsed, minimum, maximum);
    };
    const bool latest_motion_enabled = [] {
        const char* value = std::getenv("RM_DISPLAYD_LATEST_MOTION");
        return value != nullptr && value[0] != '0' &&
            std::strcmp(value, "false") != 0 && std::strcmp(value, "off") != 0;
    }();
    // Colour #6 cleans on every accepted frame, so its actuator cost is
    // per-frame latency. color_full is a complete pigment cycle by itself;
    // "bleach"/"bleach+color" stay available as panel diagnostics only.
    const auto full_gpu_cleanup_stage = rm::android::parse_full_gpu_cleanup_stage(
        std::getenv("RM_DISPLAYD_GPU_GHOST_CLEANUP"));
    const auto full_gpu_cleanup = rm::android::full_gpu_cleanup_method(
        full_gpu_cleanup_stage);
    if (full_gpu_cleanup_stage != rm::android::FullGpuCleanupStage::color_full_only) {
        std::cerr << "colour #6 cleanup actuator: diagnostic override "
                  << rm::android::panel_cleanup_method_name(full_gpu_cleanup)
                  << '\n';
    }
    const auto full_gpu_burst_quiet_ns =
        env_unsigned("RM_DISPLAYD_GPU_FULL_BURST_QUIET_MS", 300, 50, 2000) *
        1'000'000ULL;
    // Complete-scene producers are release-fence throttled by this slow panel:
    // Kindle animation frames commonly arrive 300-500 ms apart even though the
    // app is still in one continuous swipe. The generic 250-ms quiet value
    // therefore fired a Color-clean full settle in the middle of the gesture,
    // then treated the remaining frames as another animation. Keep this bound
    // event-driven and mode-local: every admitted animation frame re-arms it,
    // and without a changed frame it cannot create panel work.
    const std::uint64_t full_gpu_animation_quiet_ns =
        env_unsigned("RM_DISPLAYD_GPU_FULL_ANIMATION_QUIET_MS", 600, 250, 2000) *
        1'000'000ULL;
    rm::android::MotionMode motion({
        latest_motion_enabled,
        env_unsigned("RM_DISPLAYD_MOTION_MAX_FRAME_AGE_MS", 250, 10, 2000) *
            1'000'000ULL,
        static_cast<std::uint32_t>(env_unsigned(
            "RM_DISPLAYD_MOTION_MAX_STALE_DROPS", 1, 1, 64)),
        env_unsigned("RM_DISPLAYD_MOTION_MAX_TAIL_MS", 1200, 300, 5000) *
            1'000'000ULL,
    });
    // While a finger is actively on the glass, no deferred quality work may
    // start a panel update: a settle firing in the gap between two flicks
    // occupies Quill for hundreds of milliseconds and the next gesture then
    // visibly queues behind cosmetics.
    const auto touch_hold_ns =
        env_unsigned("RM_DISPLAYD_TOUCH_HOLD_MS", 400, 0, 5000) * 1'000'000ULL;
    // The event-driven activity gate and terminal-pending motion state own the
    // cancellation window now. Keep this knob only as a diagnostic escape
    // hatch; the panel owner still provides its separate 50-ms race guard.
    const auto repair_guard_ns =
        env_unsigned("RM_DISPLAYD_REPAIR_GUARD_MS", 0, 0, 2000) * 1'000'000ULL;
    const auto motion_touch_slop = static_cast<std::int64_t>(env_unsigned(
        "RM_DISPLAYD_MOTION_TOUCH_SLOP", 32, 1, 2000));
    const std::string motion_ready_file = [] {
        const char* value = std::getenv("RM_DISPLAYD_MOTION_READY_FILE");
        return value != nullptr && *value != '\0'
            ? std::string(value)
            : std::string("/run/remarkable-android/android-ready");
    }();
    const auto motion_ready_grace_ns = env_unsigned(
        "RM_DISPLAYD_MOTION_READY_GRACE_MS", 0, 0, 10000) * 1'000'000ULL;
    // Fast A2 checkpoints leave residue in proportion to the area they drive.
    // Express the threshold as a percentage of one panel so it remains easy to
    // tune from a systemd override: 800 means eight panel-equivalents. Zero
    // disables motion-triggered full flashes without disabling exact settles.
    auto motion_flash_debt_percent = env_unsigned(
        "RM_DISPLAYD_MOTION_FLASH_DEBT_PERCENT", 800, 0, 100000);
    const auto motion_flash_min_session_percent = env_unsigned(
        "RM_DISPLAYD_MOTION_AREA_NORMALIZE_PERCENT", 75, 1, 100);
    constexpr auto kPanelPixels = static_cast<std::uint64_t>(
        rm::android::kDisplayWidth) * rm::android::kDisplayHeight;
    auto motion_flash_debt_threshold_pixels =
        kPanelPixels * motion_flash_debt_percent / 100U;
    // Optional diagnostic downgrade retained for A/B work. Production small
    // updates below are deliberately different: their regions come from the
    // complete RGB comparison rather than producer damage, and only those
    // proven tiles receive a partial waveform.
    const auto full_gpu_clean_minimum_pixels =
        kPanelPixels *
        env_unsigned("RM_DISPLAYD_GPU_FULL_CLEAN_MIN_PERCENT", 0, 0, 100) / 100U;
    // Color clean still compares every RGB pixel. A minute clock tick, battery
    // glyph, caret, or similarly small change below 0.5% of the panel is then
    // presented from the exact scan's changed-pixel regions instead of buying a
    // whole-panel clean or being stranded until unrelated activity. The old
    // environment name remains compatible with deployed diagnostics; zero
    // disables this bounded partial exception.
    const auto full_gpu_small_partial_max_pixels = static_cast<std::uint64_t>(
        env_unsigned("RM_DISPLAYD_GPU_FULL_IDLE_MAX_CHANGED_PIXELS",
                     static_cast<unsigned long>(kPanelPixels / 200U), 0,
                     static_cast<unsigned long>(kPanelPixels)));
    // Raw changed-pixel count alone can describe sparse churn spread across
    // the panel. Keep the tile-rounded physical drive bounded as well; clocks
    // occupy a tiny fraction of this five-percent ceiling.
    constexpr auto kLowDriftSmallUpdateMaxDamagePixels = kPanelPixels / 20U;
    // Guarded by present_mutex. android-ready is already the boot-completion
    // lifetime gate. An additional two-second grace, previously measured from
    // the first frame rather than marker creation, disabled the fast path for
    // exactly the first interaction after a reconnect and looked like another
    // pipeline stall. Keep an override for diagnostics, but no production tax.
    std::uint64_t motion_ready_since_ns = 0;
    // Guarded by present_mutex. These are only hints from acknowledged frames;
    // the final exact state always comes from HWC's repaint ACK response.
    std::vector<rm::android::Rect> motion_damage;
    // The actual region moved during this motion session. Unlike
    // motion_damage, it survives fast frames and deliberately excludes the
    // full-screen exact tail, so a below-threshold terminal quality pass stays
    // bounded to what moved. An earned ghost-debt refresh deliberately widens
    // the final waveform to the full panel.
    std::vector<rm::android::Rect> motion_session_damage;
    // Snapshot of the backend owner's successfully submitted mono-fast area at
    // session entry. The terminal delta counts real panel deposits, not guest
    // frames which were coalesced away before Quill saw them.
    rm::android::MotionGhostDebtLedger motion_ghost_debt;
    // Damage from a host-owned panel job canceled by a newer interaction.
    // The next complete canonical frame carries it, so cancellation can never
    // leave a region stale on glass.
    std::vector<rm::android::Rect> canceled_panel_damage;
    rm::android::PolicyConfig policy_config;
    policy_config.status_bar_height_pixels = static_cast<std::uint32_t>(env_unsigned(
        "RM_DISPLAYD_STATUS_BAR_HEIGHT_PX",
        policy_config.status_bar_height_pixels, 0, rm::android::kDisplayHeight));
    rm::android::DisplayPolicy policy(policy_config);
    // Color clean coalesces complete GPU scenes before TileDiffer/DisplayPolicy
    // sees them. Observe producer cadence at frame admission as well, so the
    // second large frame can bypass that idle-only coalescer and carry explicit
    // animation evidence into the ordinary, pixel-exact policy decision.
    rm::android::LargeAnimationDetector admission_animation_detector;
    // The foreground generation is the ownership boundary. A substantive
    // first redraw proves that the real app surface, rather than an isolated
    // splash/skeleton update, reached the panel. A fresh exact composition and
    // the trailing quiet gate below provide the endpoint. Repeated in-app
    // cleans remain proportional physical pigment debt.
    constexpr auto kDefaultActivityRefreshPercent = 75U;
    constexpr auto kDefaultActivityRefreshPixels =
        kPanelPixels * kDefaultActivityRefreshPercent / 100U;
    const auto activity_refresh_min_pixels = env_unsigned(
        "RM_DISPLAYD_ACTIVITY_REFRESH_MIN_PIXELS",
        static_cast<unsigned>(kDefaultActivityRefreshPixels), 1,
        static_cast<unsigned>(kPanelPixels));
    const auto activity_refresh_repeat_debt_percent = env_unsigned(
        "RM_DISPLAYD_ACTIVITY_REPEAT_DEBT_PERCENT", 100, 0, 100000);
    const auto activity_refresh_repeat_debt_pixels =
        kPanelPixels * activity_refresh_repeat_debt_percent / 100U;
    const auto cold_activity_substantive_presents = static_cast<std::uint32_t>(
        env_unsigned("RM_DISPLAYD_COLD_ACTIVITY_PRESENTS", 3, 1, 8));
    const auto activity_refresh_quiet_ns =
        static_cast<std::uint64_t>(options.settled_refresh_quiet.count()) *
        1'000'000ULL;
    // Flicker-reduced remains less eager than the five clean modes: a static
    // launch below 1.5 panel-equivalents does not flash, while a multi-stage
    // load cannot accumulate eight
    // panel-equivalents of merged partial colour before receiving a terminal
    // clean. Repeated component activity gets an even wider two-panel budget.
    const auto flicker_activity_initial_percent = env_unsigned(
        "RM_DISPLAYD_FLICKER_ACTIVITY_INITIAL_PERCENT", 150, 1, 100000);
    const auto flicker_activity_repeat_percent = env_unsigned(
        "RM_DISPLAYD_FLICKER_ACTIVITY_REPEAT_PERCENT", 200, 1, 100000);
    const auto flicker_activity_initial_pixels =
        kPanelPixels * flicker_activity_initial_percent / 100U;
    const auto flicker_activity_repeat_pixels =
        kPanelPixels * flicker_activity_repeat_percent / 100U;
    rm::android::ActivityRefreshLedger activity_refresh({
        activity_refresh_min_pixels,
        activity_refresh_repeat_debt_pixels,
        activity_refresh_quiet_ns,
        cold_activity_substantive_presents,
    });
    // Guarded by present_mutex. Android can publish TaskMovedToFront well
    // before its authoritative top-task snapshot. Preserve only panel work
    // completed after that early edge so clean modes #1-#5 can account for a
    // launch that was already visible when the later activity edge arrives.
    // Which actuator an earned whole-panel cleanup uses. Color #6 keeps its own
    // selection so the RM_DISPLAYD_GPU_GHOST_CLEANUP diagnostic still reaches
    // every cleanup it performs, not merely the ones a frame requested inline.
    const auto cleanup_method_for = [&](rm::android::PolicyOverride mode,
                                        rm::android::FullRefreshCause cause) {
        return rm::android::is_complete_scan_override(mode)
            ? full_gpu_cleanup
            : rm::android::automatic_cleanup_method(mode, cause);
    };
    // Guarded by present_mutex. Color #6 stops cleaning only while a foreground
    // transition is assembling its first screen. An application that never
    // settles - one that animates forever, or dies mid-launch - must not keep
    // that window open: without a bound it would silently turn the mode that
    // cleans into the modes that do not. After this, every settled change is
    // cleaned again whatever the ledger still believes.
    const auto full_gpu_launch_deposit_ns =
        env_unsigned("RM_DISPLAYD_GPU_FULL_LAUNCH_DEPOSIT_MS", 30'000, 0, 300'000) *
        1'000'000ULL;
    // TaskMovedToFront precedes the authoritative foreground activity on some
    // apps. Keep Color #6's intervening scenes visible through a non-cleaning
    // deposit, then let the normal activity/settled owner perform one terminal
    // pigment cycle. Zero is an intentionally complete runtime rollback: it
    // disables both the waveform substitution and its owner-queue race guard.
    const auto full_gpu_transition_deposit_ns =
        env_unsigned("RM_DISPLAYD_GPU_TRANSITION_DEPOSIT_MS", 5'000, 0, 30'000) *
        1'000'000ULL;
    const auto full_gpu_transition_commit_guard_ns =
        full_gpu_transition_deposit_ns == 0
            ? 0
            : env_unsigned("RM_DISPLAYD_GPU_TRANSITION_COMMIT_GUARD_MS", 100,
                           0, 500) * 1'000'000ULL;
    std::uint64_t full_gpu_launch_deposit_until_ns = 0;
    rm::android::TransitionDepositWindow full_gpu_transition_deposit;
    const auto begin_activity_refresh = [&](rm::android::PolicyOverride mode,
                                            std::uint64_t generation,
                                            std::uint64_t changed_at,
                                            bool cold_start) {
        // The authoritative edge now owns the transition. Its longer launch
        // deposit below takes over without leaving a gap between the gates.
        full_gpu_transition_deposit.clear();
        full_gpu_launch_deposit_until_ns = full_gpu_launch_deposit_ns == 0
            ? 0
            : steady_now_ns() + full_gpu_launch_deposit_ns;
        if (mode == rm::android::PolicyOverride::color) {
            // The 150% cumulative gate already requires more than one whole
            // application surface, so the clean modes' separate three
            // near-full-stage cold veto would only strand coalesced loaders.
            activity_refresh.begin(generation, changed_at, false,
                                   flicker_activity_initial_pixels,
                                   flicker_activity_repeat_pixels);
        } else {
            activity_refresh.begin(generation, changed_at, cold_start);
        }
    };
    // The real target-density bar edges, unlike the tile-rounded
    // classification height above. Content presentations are
    // clipped to the band between them unless the producer itself declared
    // bar damage; see the boundary-tile note at the clip site.
    const auto content_band_top = static_cast<std::int32_t>(env_unsigned(
        "RM_DISPLAYD_STATUS_BAR_CLIP_PX", rm::android::kStatusBarHeight, 0,
        rm::android::kDisplayHeight));
    const auto content_band_bottom = static_cast<std::int32_t>(
        rm::android::kDisplayHeight - env_unsigned(
            "RM_DISPLAYD_NAV_BAR_CLIP_PX", rm::android::kNavigationBarHeight, 0,
            rm::android::kDisplayHeight));
    const auto content_band_pixels = static_cast<std::uint64_t>(
        rm::android::kDisplayWidth) * static_cast<std::uint64_t>(
            std::max<std::int32_t>(0, content_band_bottom - content_band_top));
    // A settled request is terminal ownership, not a second debt ledger. A
    // clock/status update which lands while the first clean is in flight must
    // not re-arm it; require at least one percent of real application-band RGB
    // change before moving that endpoint.
    const auto settled_full_rearm_pixels =
        std::max<std::uint64_t>(1, content_band_pixels / 100U);
    const auto reader_min_content_percent = env_unsigned(
        "RM_DISPLAYD_READER_MIN_CONTENT_PERCENT", 60, 1, 100);
    rm::android::ReaderRefreshLedger reader_refresh({
        content_band_pixels * reader_min_content_percent / 100U,
        activity_refresh_quiet_ns,
        env_unsigned("RM_DISPLAYD_READER_PAGE_GAP_MS", 750, 100, 10000) *
            1'000'000ULL,
    });
    const auto make_panel_context = [=, &policy](
            bool status_bar_only, rm::android::FullRefreshCause cause,
            rm::android::PanelCleanupMethod cleanup_method =
                rm::android::PanelCleanupMethod::none,
            bool reader_page_candidate = false,
            std::uint64_t reader_generation = 0,
            std::uint64_t scene_generation = 0,
            std::uint64_t scene_identity = 0,
            std::uint64_t replaceable_guard_ns = 0) {
        rm::android::PanelJobContext context;
        context.status_bar_only = status_bar_only;
        context.monochrome_output = rm::android::is_monochrome_override(
            policy.override_mode());
        context.full_refresh_cause = cause;
        context.cleanup_method = cleanup_method;
        context.content_top = content_band_top;
        context.content_bottom = content_band_bottom;
        context.per_region_waveforms = true;
        context.reader_page_candidate = reader_page_candidate;
        context.reader_interaction_generation = reader_generation;
        context.scene_generation = scene_generation;
        context.scene_identity = scene_identity;
        context.replaceable_guard_ns = replaceable_guard_ns;
        return context;
    };
    rm::android::ColorAdjustment color_adjustment;
    {
        std::ifstream color_input(options.color_file);
        if (color_input) {
            const std::string color_text((std::istreambuf_iterator<char>(color_input)),
                                         std::istreambuf_iterator<char>());
            color_adjustment = rm::android::parse_color_adjustment(color_text);
        }
    }
    rm::android::PerformanceMetrics metrics;
    metrics.set_motion_ghost_debt_threshold(motion_flash_debt_threshold_pixels);
    server.set_timing_observer([&metrics](const rm::android::FrameReceiveTimings& sample) {
        metrics.record_transport({sample.direct,
                                  sample.metadata_dropped,
                                  sample.fence_deferred,
                                  sample.dma_sync_start_ns,
                                  sample.mapping_ns,
                                  sample.cpu_prep_ns,
                                  sample.consume_ns,
                                  sample.cpu_fini_ns,
                                  sample.dma_sync_end_ns,
                                  sample.acknowledgement_ns,
                                  sample.packet_to_ack_ns,
                                  sample.post_ack_ns});
    });
    // How long a finished stroke waits for the app's own render before the
    // overlay is retired without evidence. Retiring early repaints the stroke
    // region from a canonical frame that does not contain the stroke yet, so
    // the ink visibly disappears and the app's version arrives afterwards -
    // the "canvas catching up" flicker. Third-party renderers on this device
    // routinely need most of a second per frame, so the default is generous;
    // the overlay is still removed the moment real evidence arrives.
    // RM_DISPLAYD_INK_COMMIT_WAIT_MS overrides.
    const std::uint64_t ink_commit_wait_ns = [] {
        const char* value = std::getenv("RM_DISPLAYD_INK_COMMIT_WAIT_MS");
        std::uint64_t wait_ms = 2000;
        if (value != nullptr) {
            char* end = nullptr;
            const auto parsed = std::strtoul(value, &end, 10);
            if (end != value) wait_ms = std::clamp<unsigned long>(parsed, 50UL, 10000UL);
        }
        return wait_ms * 1'000'000ULL;
    }();
    rm::android::InkOverlay ink_overlay{50'000'000ULL, 32768, ink_commit_wait_ns,
                                        2'000'000ULL};
    std::mutex ink_overlay_mutex;
    std::atomic_bool ink_stroke_active{false};
    // Wall-clock of the most recent pen event. The frame path needs this
    // because a stroke boundary is not a pause: the pen lifts between letters
    // and words, and a frame presented in those gaps repaints the page under
    // the writer's hand.
    std::atomic<std::uint64_t> last_ink_activity_ns{0};
    std::mutex ink_activity_mutex;
    std::condition_variable ink_activity_changed;
    // Touched by both the frame loop and the DeferredPresenter worker.
    std::atomic<std::uint64_t> received{0};
    // Timestamp the beginning of every guest-frame admission, including
    // frames later coalesced or acknowledged without a panel update. This is
    // the producer-quiet boundary used by the animation endpoint: a slow
    // waveform can finish after newer guest work was already seen.
    std::atomic<std::uint64_t> last_frame_activity_ns{0};
    // Unlike last_frame_activity_ns, this advances only when TileDiffer found
    // a visible RGB change. Per-app tap-count cleanup keys off this endpoint,
    // so an unchanged SurfaceFlinger transaction can never manufacture a
    // flash merely by arriving after the threshold tap.
    std::atomic<std::uint64_t> last_canonical_change_ns{0};
    // Whole-panel Home/SystemUI endpoint requests deliberately ignore clocks,
    // navbar redraws, and other tiny canonical changes. This advances only for
    // a substantive RGB change inside the application band.
    std::atomic<std::uint64_t> last_settled_content_change_ns{0};
    std::mutex tap_refresh_mutex;
    rm::android::TapRefreshCounter tap_refresh_counter;
    std::atomic<std::uint64_t> tap_refresh_request_generation{0};
    std::atomic<std::uint64_t> tap_refresh_cancel_generation{0};
    std::atomic<std::uint64_t> tap_refresh_baseline_change_ns{0};
    std::atomic<std::uint64_t> tap_refresh_requested_at_ns{0};
    // A bounded settled refresh must not be restarted by a clock tick, navbar
    // button release, or app frame wholly outside its rectangle. The refresh
    // worker publishes one active region generation; frame admission records
    // activity only when producer damage actually intersects that region.
    std::atomic<std::uint64_t> settled_region_generation{0};
    std::atomic<std::uint64_t> settled_region_activity_ns{0};
    std::atomic<std::int32_t> settled_region_x{0};
    std::atomic<std::int32_t> settled_region_y{0};
    std::atomic<std::int32_t> settled_region_width{0};
    std::atomic<std::int32_t> settled_region_height{0};
    // Admission precedes DMA-BUF synchronization, optional CPU composition,
    // and TileDiffer. An activity endpoint cannot call that work "quiet" while
    // a healthy frame is still being consumed.
    std::atomic_bool frame_receive_in_flight{false};

    // The differ, policy, settle refresher and present_epoch are shared between
    // the frame-server loop and the DeferredPresenter worker; present_mutex
    // serializes them so the tile-diff reference always matches the panel.
    // present_epoch increments on every real panel update (not on settle
    // requalify, which re-pushes identical content) so a delayed frame can tell
    // whether a newer frame already superseded it.
    std::mutex present_mutex;
    rm::android::DisplaySnapshotServer snapshot_server;
    {
        std::string snapshot_error;
        if (!snapshot_server.start(
                options.snapshot_socket, rm::android::kHostInkGroup,
                [&](const rm::android::DisplaySnapshotRequestWire& request,
                    std::vector<std::byte>& output, std::string& provider_error) {
                    std::lock_guard lock(present_mutex);
                    if (!differ.is_initialized() || !differ.canonical_format()) {
                        provider_error = "no canonical Android frame is available";
                        return false;
                    }
                    return rm::android::make_display_snapshot_rgb565(
                        differ.last_frame(), *differ.canonical_format(), request,
                        output, provider_error);
                }, snapshot_error)) {
            // Display remains boot-critical and must not be taken down by an
            // ancillary capture endpoint. Margin Notes logs a bounded miss and
            // retries; device verification requires this socket to be live.
            std::cerr << "snapshot server: " << snapshot_error << '\n';
        } else {
            std::cerr << "displayd: canonical snapshot socket="
                      << options.snapshot_socket << '\n';
        }
    }
    std::uint64_t present_epoch = 0;
    // Guarded by present_mutex: when the panel was last written, and whether
    // what it currently holds was flattened to luminance.
    std::uint64_t last_present_ns = 0;
    std::optional<rm::android::UpdateMode> last_completed_mode;
    std::uint64_t last_completed_enqueued_ns = 0;
    bool last_completed_whole_panel = false;
    bool last_completed_monochrome_output = false;
    std::uint64_t last_completed_color_full_sequence = 0;
    std::uint64_t last_completed_color_full_enqueued_ns = 0;
    std::atomic<std::uint64_t> startup_final_clean_completed_ns{0};
    std::atomic<std::uint64_t> startup_final_clean_content_activity_ns{0};
    std::uint64_t last_completed_full_scene_generation = 0;
    std::uint64_t last_completed_full_scene_identity = 0;
    // The settled-refresh worker needs proof of its exact panel submission,
    // even when a newer frame completes before the worker drains the owner's
    // completion mailbox. A later sequence alone is not proof: the terminal
    // request may have been replaced while it was still pending.
    std::atomic<std::uint64_t> watched_settled_sequence{0};
    std::atomic<std::uint64_t> completed_settled_sequence{0};
    // Color clean's large-animation endpoint is confirmed by a fresh exact
    // SurfaceFlinger composition. A host-side re-present of the last canonical
    // frame can overtake producer work held behind the panel fence; keeping
    // this bit under present_mutex makes every intervening guest frame remain
    // on mono-fast until the explicit probe response arrives.
    bool animation_exact_probe_pending = false;
    // Guarded by present_mutex. Which tiles the producer has declared since the
    // canonical image was last verified. An exact audit compares its result
    // against this: tiles that changed while never having been declared are the
    // omissions the audit exists to catch, and they are the only honest measure
    // of whether it is earning its cost.
    constexpr std::uint32_t kAuditTileSize = 32;
    const std::uint32_t audit_tile_columns =
        (rm::android::kDisplayWidth + kAuditTileSize - 1) / kAuditTileSize;
    const std::uint32_t audit_tile_rows =
        (rm::android::kDisplayHeight + kAuditTileSize - 1) / kAuditTileSize;
    std::vector<std::uint8_t> hinted_tiles_since_exact(
        static_cast<std::size_t>(audit_tile_columns) * audit_tile_rows, 0);
    const auto mark_hinted_tiles = [&](std::span<const rm::android::Rect> hint) {
        for (const auto& rect : hint) {
            if (rect.empty()) continue;
            const auto left = std::max<std::int64_t>(0, rect.x) / kAuditTileSize;
            const auto top = std::max<std::int64_t>(0, rect.y) / kAuditTileSize;
            const auto right = std::min<std::int64_t>(
                rm::android::kDisplayWidth,
                static_cast<std::int64_t>(rect.x) + rect.width);
            const auto bottom = std::min<std::int64_t>(
                rm::android::kDisplayHeight,
                static_cast<std::int64_t>(rect.y) + rect.height);
            if (right <= 0 || bottom <= 0) continue;
            for (auto row = top; row <= (bottom - 1) / kAuditTileSize; ++row) {
                for (auto column = left; column <= (right - 1) / kAuditTileSize; ++column) {
                    if (row < audit_tile_rows && column < audit_tile_columns)
                        hinted_tiles_since_exact[static_cast<std::size_t>(row) *
                                                 audit_tile_columns + column] = 1;
                }
            }
        }
    };
    // Tiles inside `damage` that no hint since the last exact frame covered.
    const auto count_undeclared_tiles = [&](std::span<const rm::android::Rect> damage,
                                            std::uint64_t& pixels) {
        std::uint64_t tiles = 0;
        pixels = 0;
        for (const auto& rect : damage) {
            if (rect.empty()) continue;
            const auto left = std::max<std::int64_t>(0, rect.x) / kAuditTileSize;
            const auto top = std::max<std::int64_t>(0, rect.y) / kAuditTileSize;
            const auto right = std::min<std::int64_t>(
                rm::android::kDisplayWidth,
                static_cast<std::int64_t>(rect.x) + rect.width);
            const auto bottom = std::min<std::int64_t>(
                rm::android::kDisplayHeight,
                static_cast<std::int64_t>(rect.y) + rect.height);
            if (right <= 0 || bottom <= 0) continue;
            for (auto row = top; row <= (bottom - 1) / kAuditTileSize; ++row) {
                for (auto column = left; column <= (right - 1) / kAuditTileSize; ++column) {
                    if (row >= audit_tile_rows || column >= audit_tile_columns) continue;
                    if (hinted_tiles_since_exact[static_cast<std::size_t>(row) *
                                                 audit_tile_columns + column] != 0)
                        continue;
                    ++tiles;
                    const auto tile_right = std::min<std::int64_t>(
                        rm::android::kDisplayWidth, (column + 1) * kAuditTileSize);
                    const auto tile_bottom = std::min<std::int64_t>(
                        rm::android::kDisplayHeight, (row + 1) * kAuditTileSize);
                    pixels += static_cast<std::uint64_t>(
                                  tile_right - column * kAuditTileSize) *
                              static_cast<std::uint64_t>(
                                  tile_bottom - row * kAuditTileSize);
                }
            }
        }
        return tiles;
    };
    // An exact tail this daemon still owes, kept across frame replacement and
    // reconnects: the request outlives the frame that discovered the need.
    bool exact_audit_owed = false;
    enum class ExactCleanupOwner { activity, reader };
    struct PendingExactCleanup {
        ExactCleanupOwner owner{ExactCleanupOwner::activity};
        rm::android::PanelCleanupMethod method{
            rm::android::PanelCleanupMethod::color_full};
        std::uint64_t generation{};
    };
    // One cleanup endpoint can ask HWC for a complete SurfaceFlinger
    // composition. TileDiffer::is_exact() only proves which buffer rows were
    // scanned; a retained app buffer can cover every tile while still holding
    // application pixels behind the status/navigation layers. The response to
    // this specific request is therefore the only frame allowed to carry the
    // activity-owned whole-panel cleanup.
    std::optional<PendingExactCleanup> pending_exact_cleanup;
    const auto clear_exact_cleanup_owner = [&](ExactCleanupOwner owner) {
        if (pending_exact_cleanup && pending_exact_cleanup->owner == owner)
            pending_exact_cleanup.reset();
    };
    // Guarded by present_mutex. Status-bar churn contributes to the numeric
    // pigment debt but must never be the reason a whole-panel cleanup begins.
    // Once real page content has been submitted, the refresh worker may pay
    // the completed debt at Policy's absolute quiet deadline.
    bool content_debt_seen = false;
    // Matches PolicyConfig::settle_interval_ns: a postponed mono requalify
    // retries after one settle interval, so it lands in the same quiet window
    // a deferred settle would have used.
    constexpr std::uint64_t kSettleRescheduleNs = 180'000'000ULL;
    auto last_logged_mode = rm::android::UpdateMode::color_full;
    // Byte order of the differ's canonical frame - what every consumer of
    // differ.last_frame() must decode. Distinct from the wire order of the
    // most recent frame, which is only logged.
    std::optional<rm::android::PixelFormat> last_pixel_format;
    std::optional<rm::android::PixelFormat> last_wire_format;
    // Must be called with present_mutex held. Latest-frame admission is
    // intentionally asynchronous; only these owner-thread completions prove
    // that Quill accepted a waveform. Keeping policy debt, mode state and
    // metrics here prevents a replaceable color_full request from being
    // reported as applied and forgotten before it reaches the panel.
    const auto drain_panel_completions = [&] {
        for (const auto& completion : backend->take_panel_completions()) {
            metrics.record_panel_regions(completion.content_pixels,
                                         completion.strip_pixels,
                                         completion.reader_page_candidate);
            policy.record_completed(completion.mode, completion.content_pixels,
                                    completion.completed_ns);
            last_present_ns = std::max(last_present_ns, completion.completed_ns);
            last_completed_mode = completion.mode;
            last_completed_enqueued_ns = completion.enqueued_ns;
            last_completed_whole_panel =
                completion.mode == rm::android::UpdateMode::color_full ||
                rm::android::damage_area(completion.damage) >= kPanelPixels;
            last_completed_monochrome_output = completion.monochrome_output;
            if (completion.scene_generation != 0 &&
                completion.scene_identity != 0) {
                last_completed_full_scene_generation =
                    completion.scene_generation;
                last_completed_full_scene_identity = completion.scene_identity;
            } else {
                // An untagged host repaint, motion job, or legacy-mode update
                // may have changed glass independently of the last complete
                // Color #6 scene. Forget that identity rather than treating a
                // later hash match as proof that those pixels are still clean.
                last_completed_full_scene_generation = 0;
                last_completed_full_scene_identity = 0;
            }
            if (completion.sequence ==
                watched_settled_sequence.load(std::memory_order_acquire)) {
                completed_settled_sequence.store(completion.sequence,
                                                 std::memory_order_release);
            }
            if (completion.mode == rm::android::UpdateMode::color_full) {
                // A physical full clean starts a fresh per-app interaction
                // budget and subsumes any threshold request that was waiting
                // for its content endpoint.
                {
                    std::lock_guard tap_lock(tap_refresh_mutex);
                    tap_refresh_counter.reset();
                    tap_refresh_cancel_generation.store(
                        tap_refresh_request_generation.load(
                            std::memory_order_acquire),
                        std::memory_order_release);
                }
                metrics.record_cleanup_method(
                    static_cast<std::uint8_t>(
                        completion.requested_cleanup_method),
                    static_cast<std::uint8_t>(completion.applied_cleanup_method));
                activity_refresh.record_clean(completion.completed_ns,
                                              completion.enqueued_ns);
                reader_refresh.record_clean(completion.completed_ns,
                                            completion.enqueued_ns);
                // Only owner-thread completion proves that the pigment was
                // actually cleaned. Pay exactly the mono-fast counter visible
                // at this completion, not a later queue snapshot which may
                // already include a new scroll after the full refresh.
                motion_ghost_debt.paid(completion.mono_fast_pixels);
                last_completed_color_full_sequence = completion.sequence;
                last_completed_color_full_enqueued_ns = completion.enqueued_ns;
                content_debt_seen = false;
                metrics.record_full_refresh(completion.automatic_full_refresh);
                metrics.record_full_refresh_cause(
                    static_cast<std::uint8_t>(completion.full_refresh_cause));
                std::cerr << "full refresh applied: cause="
                          << rm::android::full_refresh_cause_name(
                                 completion.full_refresh_cause)
                          << " requested_cleanup="
                          << rm::android::panel_cleanup_method_name(
                                 completion.requested_cleanup_method)
                          << " applied_cleanup="
                          << rm::android::panel_cleanup_method_name(
                                 completion.applied_cleanup_method)
                          << " sequence=" << completion.sequence << '\n';
            } else if (completion.content_pixels != 0) {
                content_debt_seen = true;
                activity_refresh.observe_content(
                    completion.content_pixels, completion.completed_ns,
                    completion.enqueued_ns);
                if (completion.reader_page_candidate &&
                    reader_refresh.observe_candidate(
                        completion.content_pixels, completion.completed_ns,
                        completion.enqueued_ns,
                        completion.reader_interaction_generation)) {
                    std::cerr << "reader cleanup earned: pages="
                              << reader_refresh.pages_since_clean()
                              << " threshold=" << reader_refresh.refresh_pages()
                              << " generation=" << reader_refresh.generation()
                              << '\n';
                }
            }
            if (completion.mode != last_logged_mode) {
                last_logged_mode = completion.mode;
                std::cerr << "waveform applied: "
                          << rm::android::update_mode_name(completion.mode)
                          << " sequence=" << completion.sequence
                          << " damage_pixels=" << completion.changed_pixels << '\n';
            }
            metrics.set_reader_refresh(
                reader_refresh.enabled(), reader_refresh.refresh_pages(),
                reader_refresh.pages_since_clean(),
                reader_refresh.candidate_presents(), reader_refresh.pending());
        }
    };
    // Settle requalify: once motion stops, re-present the settled pixels from
    // the differ's pristine copy with the settled waveform. This must be a
    // full update rather than backend->refresh(): the mono waveforms flatten
    // the panel buffer to luminance during copy-in, so a waveform-only refresh
    // of that buffer would re-send grey pixels and colour could never return
    // after an interaction (the "shade stays mono until something else
    // repaints" defect).
    DeferredRefresher deferred([&](std::vector<rm::android::Rect> damage,
                                   rm::android::UpdateMode mode, std::uint64_t sequence,
                                   bool motion_terminal,
                                   bool wait_for_panel_quiet) {
        // Quill work is non-preemptible once submitted. Keep settled/color
        // requalification out of the single backend owner while predictive
        // ink is active, then run it immediately after pen-up.
        std::unique_lock lock(present_mutex, std::defer_lock);
        bool deferral_recorded = false;
        while (running) {
            {
                std::lock_guard completion_lock(present_mutex);
                drain_panel_completions();
            }
            {
                std::unique_lock activity_lock(ink_activity_mutex);
                if (ink_stroke_active.load(std::memory_order_relaxed)) {
                    if (!deferral_recorded) {
                        metrics.record_refresh_deferred_for_ink();
                        deferral_recorded = true;
                    }
                    ink_activity_changed.wait(activity_lock, [&] {
                        return !running ||
                               !ink_stroke_active.load(std::memory_order_relaxed);
                    });
                }
            }
            if (!running) return;
            lock.lock();
            if (!ink_stroke_active.load(std::memory_order_relaxed)) break;
            lock.unlock();
        }
        if (motion_terminal && !motion.owns_terminal(sequence)) {
            // A resumed fling superseded this exact tail after its timer had
            // popped but before it acquired present_mutex. Return the region
            // to the continuing session rather than letting a stale quality
            // waveform slip through the cancellation gap.
            canceled_panel_damage.insert(canceled_panel_damage.end(),
                                         damage.begin(), damage.end());
            motion_damage.insert(motion_damage.end(), damage.begin(), damage.end());
            motion_session_damage.insert(motion_session_damage.end(),
                                         damage.begin(), damage.end());
            canceled_panel_damage =
                rm::android::normalize_damage(canceled_panel_damage);
            motion_damage = rm::android::normalize_damage(motion_damage);
            motion_session_damage =
                rm::android::normalize_damage(motion_session_damage);
            return;
        }
        // Never manufacture a repair before a canonical app frame exists.
        // Motion frames remain full resolution; the exact tail exists to
        // restore colour/quality after mono-fast, not to replace sampled data.
        if (!differ.is_initialized() || !last_pixel_format)
            return;
        // A timer-selected re-present of the last Color-clean frame can race
        // producer frames which SurfaceFlinger has not been able to submit
        // while the panel fence is occupied. Ask the guest for one fresh,
        // complete composition instead. If it differs, that response is
        // shown fast and another probe is armed; only an identical response
        // is allowed to perform the terminal full clean. The fallback below
        // preserves the old behavior for a mixed-version guest which did not
        // negotiate unsolicited exact repaint requests.
        if (wait_for_panel_quiet && server.supports_repaint_push()) {
            if (animation_exact_probe_pending) return;
            animation_exact_probe_pending = true;
            std::string probe_error;
            if (server.push_exact_repaint(probe_error)) {
                std::cerr << "large animation settle: exact composition requested"
                          << " sequence=" << sequence << '\n';
                return;
            }
            animation_exact_probe_pending = false;
            std::cerr << "large animation settle probe: " << probe_error
                      << "; using canonical fallback\n";
        }
        // Resolve the settled waveform from what the region *contains*, not
        // from what changed while the motion was in flight, and keep the two
        // cases on very different budgets:
        //  - mono content: the flattening lost nothing, so a waveform-only
        //    re-swap of the panel buffer restores crispness without copying a
        //    single pixel (this is what the requalify always was before the
        //    colour work, and it is cheap enough to run after every drag);
        //  - colour content: the panel buffer holds flattened pixels, so the
        //    pristine copy in the differ must be re-presented. This pays a
        //    full copy plus the slower colour waveform, and is therefore
        //    reserved for regions that actually lost colour.
        std::string error;
        const bool colour_stale = differ.content_has_color(damage);
        // A ghost-debt terminal deliberately requests color_full. Preserve it:
        // the content-aware downgrade below is for ordinary bounded settles,
        // not for a session that explicitly earned a de-ghosting flash.
        mode = rm::android::settled_requalify_mode(
            mode, colour_stale,
            rm::android::is_monochrome_override(policy.override_mode()));
        if (mode == rm::android::UpdateMode::color_full) {
            // color_full drives the entire panel regardless of the requested
            // rectangle. Copy the entire canonical frame as well; otherwise
            // an animation settle would replay stale auxiliary-buffer pixels
            // outside the last moving region during that full waveform.
            damage = {{0, 0,
                       static_cast<std::int32_t>(rm::android::kDisplayWidth),
                       static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
        }
        // Never trust panel-side state for the settled re-present. A
        // waveform-only re-swap shows whatever the panel buffer holds; when
        // that has diverged from the canonical copy (host ink overlay writes
        // the panel directly, mono updates flatten it, swap history), settled
        // tiles revert to stale content - strokes vanish until later damage
        // happens to re-copy them. Pay the damage-sized copy for certainty.
        // Never synchronously dispatch Quill while present_mutex is held.
        // That used to hold frame admission behind a slow quality waveform,
        // which in turn held HWC's release fence and exhausted BufferQueue.
        // This immutable enqueue copies the canonical pixels now, then lets
        // the sole panel owner execute (or cancel) the repair independently.
        bool panel_queued = false;
        if (!backend->enqueue_latest(
                differ.last_frame(), damage, *last_pixel_format, mode, sequence, {}, true,
                false,
                interaction_generation.load(std::memory_order_acquire), error,
                &panel_queued, color_adjustment,
                make_panel_context(
                    false, motion_terminal
                        ? rm::android::FullRefreshCause::motion_debt
                        : rm::android::FullRefreshCause::none))) {
            std::cerr << "settled refresh: " << error << '\n';
            return;
        }
        if (mode == rm::android::UpdateMode::color_full)
            policy.mark_full_refresh_pending();
        if (!panel_queued) return;
    });
    using PostAckPresent = std::function<bool(std::string&)>;
    const auto prepare_frame = [&](std::span<const std::byte> frame, std::uint64_t sequence,
                                   std::uint64_t timestamp_ns, std::uint32_t content_hints,
                                   rm::android::PixelFormat pixel_format,
                                   std::uint32_t source_stride,
                                   std::span<const rm::android::Rect> damage_hint,
                                   std::uint32_t present_flags,
                                   std::uint64_t acquire_wait_ns,
                                   std::uint64_t guest_copy_ns,
                                   bool deferred_frame, bool force_refresh,
                                   bool motion_fast_frame,
                                   bool motion_quality_settle,
                                   bool motion_ghost_flash,
                                   bool established_animation,
                                   bool animation_probe_frame,
                                   std::span<const rm::android::Rect> motion_settle_damage,
                                   std::uint64_t frame_interaction_generation,
                                   std::uint64_t frame_reader_interaction_generation,
                                   bool wire_verified_full,
                                   bool& request_exact_audit,
                                   PostAckPresent& post_ack_present) -> bool {
        post_ack_present = {};
        request_exact_audit = false;
        const auto wire_pixel_format = pixel_format;
        // TileDiffer expands only rows/rectangles it actually inspects and
        // writes them directly into its 32-bit canonical frame. Keeping the
        // RGB565 source compressed here removes displayd's former persistent
        // 13.4 MiB full-frame expansion without changing any panel decision.
        drain_panel_completions();
        const auto total_begin = steady_now_ns();
        const bool complete_scan_frame =
            rm::android::is_complete_scan_override(policy.override_mode());
        if (startup_gate_active && startup_exact_repaint_requested &&
            (wire_verified_full || complete_scan_frame)) {
            startup_exact_frame_seen = true;
            startup_exact_frame_seen_ns = total_begin;
            std::cerr << "displayd-startup-gate: fresh exact Android frame received"
                      << " sequence=" << sequence << '\n';
        }
        // hint_status_bar_only is host-internal; strip it from guest input so a
        // guest can never suppress a whole-panel cleanup by claiming its damage
        // was status bar.
        content_hints &= ~rm::android::hint_status_bar_only;
        // Color #6's HWC path composes every layer into the client target and
        // takes neither the retained-bar nor the direct-layer shortcut, so one
        // of its frames is a complete scene by construction - the same
        // guarantee an explicitly repair-composed frame carries on the wire.
        // Everything that needs a *trustworthy whole-buffer* image keys off
        // this, so the mode needs no exact-repair round trip to clean.
        const bool complete_scene = complete_scan_frame || wire_verified_full;
        const bool exact_repair =
            (content_hints & rm::android::hint_exact_repair) != 0;
        std::optional<PendingExactCleanup> exact_cleanup_request{};
        if (complete_scene && pending_exact_cleanup)
            exact_cleanup_request.emplace(*pending_exact_cleanup);
        const bool activity_request_completed = exact_cleanup_request &&
            exact_cleanup_request->owner == ExactCleanupOwner::activity;
        const bool reader_request_completed = exact_cleanup_request &&
            exact_cleanup_request->owner == ExactCleanupOwner::reader;
        const bool activity_exact_cleanup_frame =
            activity_request_completed && activity_refresh.active() &&
            activity_refresh.earned() && exact_cleanup_request->generation ==
                activity_refresh.generation();
        const bool reader_exact_cleanup_frame =
            reader_request_completed && reader_refresh.enabled() &&
            reader_refresh.due() && exact_cleanup_request->generation ==
                reader_refresh.generation();
        const bool exact_cleanup_frame = activity_exact_cleanup_frame ||
            reader_exact_cleanup_frame;
        if (complete_scene) {
            pending_exact_cleanup.reset();
            if (activity_request_completed) {
                std::cerr << "foreground activity exact composition verified: generation="
                          << activity_refresh.generation() << '\n';
            } else if (reader_request_completed) {
                std::cerr << "reader exact composition verified: generation="
                          << reader_refresh.generation() << " pages="
                          << reader_refresh.pages_since_clean() << '\n';
            }
        }
        if (exact_repair) metrics.record_exact_repair();
        static const bool log_strips = [] {
            const char* value = std::getenv("RM_DISPLAYD_LOG_STRIPS");
            return value != nullptr && value[0] == '1';
        }();
        // Direct app buffers arrive as RGBA and host-composed exact repairs as
        // XRGB. The differ
        // now converts the minority order on ingestion, so an alternating
        // stream no longer drops its baseline and re-drives the whole panel
        // through a partial waveform. Color #6 keeps its established reset on
        // a byte-order change; its client target never changes order, so the
        // guard is inert in practice and the mode is untouched.
        if (last_wire_format && *last_wire_format != wire_pixel_format && log_strips) {
            std::cerr << "wire pixel format " << static_cast<int>(*last_wire_format)
                      << " -> " << static_cast<int>(wire_pixel_format)
                      << (complete_scan_frame ? " (complete-scan reset)"
                                              : " (converted into the canonical order)")
                      << '\n';
        }
        last_wire_format = wire_pixel_format;
        std::vector<rm::android::Rect> ink_cleanup;
        {
            std::lock_guard lock(ink_overlay_mutex);
            ink_cleanup = ink_overlay.pending_damage();
        }
        std::vector<rm::android::Rect> differ_hint;
        std::span<const rm::android::Rect> effective_damage_hint = damage_hint;
        // Diagnostic gate: ignore every guest damage hint and diff the whole
        // frame against the canonical copy. A wrong or incomplete hint then
        // cannot leave stale tiles behind, which isolates hint bugs from
        // content and transport bugs.
        static const bool ignore_damage_hints = [] {
            const char* value = std::getenv("RM_DISPLAYD_IGNORE_DAMAGE_HINTS");
            return value != nullptr && value[0] == '1';
        }();
        if (ignore_damage_hints) effective_damage_hint = {};
        // An empty hint means "scan the complete frame" and must stay empty.
        // Otherwise include speculative regions so the canonical copy absorbs
        // every app pixel needed to erase the host overlay, even when the app
        // reported only the centreline of its anti-aliased stroke.
        if (!effective_damage_hint.empty() && !ink_cleanup.empty()) {
            differ_hint.assign(damage_hint.begin(), damage_hint.end());
            differ_hint.insert(differ_hint.end(), ink_cleanup.begin(), ink_cleanup.end());
            differ_hint = rm::android::normalize_damage(differ_hint);
            effective_damage_hint = differ_hint;
        }
        std::uint64_t hinted_pixels = 0;
        for (const auto& rect : effective_damage_hint)
            hinted_pixels += static_cast<std::uint64_t>(rect.width) * rect.height;
        const auto hinted_rects = effective_damage_hint.size();
        // A panel-wide or semantic full-refresh operation must be based on a
        // source buffer verified in full. A bounded producer hint is enough
        // for an ordinary partial update, but it cannot prove that the
        // canonical host snapshot is safe to replay across the whole panel.
        // The exact-repair path is also the endpoint of the asynchronous audit
        // below, so make that invariant explicit instead of relying on HWC to
        // happen to send one full rectangle.
        // Color #6 verifies the complete buffer on every frame, so it is
        // permanently in this state rather than entering it for one repair.
        const bool require_exact_scan = complete_scan_frame ||
            force_refresh || exact_repair || motion_ghost_flash ||
            exact_cleanup_frame;
        // Only a frame the guest composed FOR a repair carries valid pixels
        // everywhere; a scan the host decided on by itself must skip the
        // retained-bar bands and leave one genuine audit owed for them.
        const bool untrusted_whole_scan = require_exact_scan && !complete_scene;
        std::span<const rm::android::Rect> scan_damage_hint =
            require_exact_scan ? std::span<const rm::android::Rect>{}
                               : effective_damage_hint;
        // The row clamp is what actually keeps bar pixels out of the
        // canonical: the differ's 32-pixel tiles straddle the bar edges, so
        // even a hint the guest clipped at the bar boundary made the boundary
        // tile's compare read bar rows from a retained present's application
        // buffer - the canonical bar edges kept absorbing app pixels, and
        // every audit visibly "healed" them back. Frames the guest flagged as
        // repair-composed, and frames whose producer declared genuine bar
        // rectangles, scan unclamped.
        const bool bar_scan_allowed = complete_scan_frame || wire_verified_full ||
            rm::android::damage_declares_system_strips(
                effective_damage_hint, content_band_top, content_band_bottom);
        const auto scan_row_top = bar_scan_allowed ? 0 : content_band_top;
        const auto scan_row_bottom = bar_scan_allowed ? -1 : content_band_bottom;
        // Color #6's producer hint is the whole panel by construction, so
        // accepting it verbatim would repaint every scroll frame across the
        // entire glass. Its cheap path is the exact scan itself.
        const bool trust_motion_damage =
            !complete_scan_frame &&
            motion_fast_frame && !require_exact_scan && differ.is_initialized() &&
            !scan_damage_hint.empty();
        // Distinguishes the cheap copy-only motion path from a full compare, so
        // "motion mode engaged" is a measurement rather than an assumption.
        if (trust_motion_damage) metrics.record_motion_accept_damage();
        const bool use_full_scene_gate = complete_scan_frame &&
            !motion_fast_frame && !motion_quality_settle;
        const auto diff_begin = steady_now_ns();
        auto damage = trust_motion_damage
            ? differ.accept_damage(frame, scan_damage_hint, source_stride,
                                   pixel_format)
            : use_full_scene_gate
                ? differ.accept_full_frame(frame, source_stride, pixel_format)
                : differ.changed(frame, scan_damage_hint, source_stride,
                                 scan_row_top, scan_row_bottom, pixel_format);
        auto diff_end = steady_now_ns();
        if (const auto canonical = differ.canonical_format())
            last_pixel_format = canonical;
        // The panel owner copies from the canonical frame, so it must decode
        // that frame's order, not the order this particular frame arrived in.
        const auto canonical_pixel_format = last_pixel_format.value_or(pixel_format);
        const auto full_scene_delta = use_full_scene_gate
            ? differ.full_frame_delta() : rm::android::FullFrameDelta{};
        const bool canonical_visible_change = use_full_scene_gate
            ? full_scene_delta.visible_change() : !damage.empty();
        if (canonical_visible_change)
            last_canonical_change_ns.store(diff_end, std::memory_order_release);
        // Color #6 already counted every changed RGB pixel during its complete
        // scan. Use that exact application-band count instead of the returned
        // whole-panel damage: a clock transaction often declares the entire
        // display and its tile-rounded bounds can exceed the one-percent gate,
        // re-arming the same Home endpoint while its first clean is in flight.
        const bool settled_content_changed = use_full_scene_gate
            ? differ.full_frame_rgb_changed_pixels_in_rows(
                  content_band_top, content_band_bottom) >=
                  settled_full_rearm_pixels
            : rm::android::damage_rearms_settled_full_refresh(
                  damage, effective_damage_hint, content_band_top,
                  content_band_bottom, settled_full_rearm_pixels);
        if (settled_content_changed) {
            last_settled_content_change_ns.store(
                diff_end, std::memory_order_release);
        }
        if (use_full_scene_gate && established_animation) {
            rm::android::DisplayTuning live_tuning;
            {
                std::lock_guard tlock(tuning_mutex);
                live_tuning = tuning;
            }
            const bool substantive = live_tuning.animation_detect_enabled &&
                rm::android::large_animation_evidence_is_substantive(
                    full_scene_delta.rgb_changed_pixels, kPanelPixels,
                    live_tuning.animation_area_fraction);
            if (!substantive) {
                std::cerr << "large animation admission rejected after RGB scan:"
                          << " sequence=" << sequence
                          << " rgb_changed_pixels="
                          << full_scene_delta.rgb_changed_pixels << '\n';
            }
            // Producer-declared whole-panel damage is allowed to bypass the
            // idle coalescer so it can be measured, but it cannot by itself
            // select mono-fast or earn a terminal full clean.
            established_animation = substantive;
        }
        if (animation_probe_frame) {
            std::cerr << "large animation settle probe: "
                      << (full_scene_delta.visible_change()
                              ? "changed; continuing fast"
                              : "stable; cleaning")
                      << " sequence=" << sequence
                      << " rgb_changed_pixels="
                      << full_scene_delta.rgb_changed_pixels << '\n';
        }
        // Bounded damage is deliberately the normal fast path. After every
        // bounded burst, ask HWC for one full-damage frame once the producer
        // has been quiet for its existing repaint debounce. The audit does not
        // refresh the panel when the hint was truthful; it only sends the
        // tiles whose pixels were omitted. Auditing tiny updates matters too:
        // an accurate status-icon hint can arrive in the same buffer as an
        // under-declared image tile, and the pixels visible inside the hint
        // cannot tell us that anything outside it was missed.
        const auto normalized_hint_pixels = rm::android::damage_area(
            effective_damage_hint,
            static_cast<std::int32_t>(rm::android::kDisplayWidth),
            static_cast<std::int32_t>(rm::android::kDisplayHeight));
        const bool bounded_hint = normalized_hint_pixels != 0 &&
                                  normalized_hint_pixels < kPanelPixels;
        // A held #1-#5 cleanup already owns the next semantic exact request.
        // Letting the ordinary bounded-damage audit ask at the same time can
        // consume HWC's one repaint response before the composition tail is
        // quiet, making the real terminal request indistinguishable from that
        // premature audit and stranding the clean behind newer pixels.
        request_exact_audit =
            !complete_scan_frame && !require_exact_scan &&
            !motion_fast_frame &&
            !motion_quality_settle && bounded_hint && !differ.is_exact();
        if (complete_scan_frame) {
            exact_audit_owed = false;
            std::fill(hinted_tiles_since_exact.begin(),
                      hinted_tiles_since_exact.end(), 0);
        } else if (require_exact_scan) {
            // This frame verified the whole panel. Anything it found in a tile
            // no hint ever declared was omitted by the producer - the failure
            // the audit exists to catch. Count it before the ledger resets.
            if (exact_repair) {
                std::uint64_t undeclared_pixels = 0;
                const auto undeclared_tiles =
                    count_undeclared_tiles(damage, undeclared_pixels);
                metrics.record_audit_frame(undeclared_tiles, undeclared_pixels);
                if (undeclared_tiles != 0)
                    std::cerr << "canonical audit: " << undeclared_tiles
                              << " undeclared tiles (" << undeclared_pixels
                              << " pixels) repaired\n";
            }
            // A scan that had to skip the retained-bar bands left them
            // unverified; the differ stays inexact and one genuine
            // guest-composed audit is still owed for them.
            if (untrusted_whole_scan) exact_audit_owed = true;
            std::fill(hinted_tiles_since_exact.begin(),
                      hinted_tiles_since_exact.end(), 0);
        } else {
            mark_hinted_tiles(effective_damage_hint);
        }
        // Host ink never enters TileDiffer's canonical app frame, so an
        // unchanged fallback frame still has real panel damage: these pixels
        // must be copied back to erase the speculative layer.
        if (!ink_cleanup.empty()) {
            damage.insert(damage.end(), ink_cleanup.begin(), ink_cleanup.end());
            damage = rm::android::normalize_damage(damage);
        }
        // Region-scoped endpoints follow pixels which actually changed in the
        // canonical frame, never the producer's declared damage. Android may
        // conservatively declare the whole display for a clock/status update;
        // treating that declaration as bottom-sheet activity was the race
        // which re-armed an already-clean overlay two or three times. Color
        // #6 still submits the complete frame, but its existing RGB scan
        // retains changed-tile observations for this control decision only.
        const auto scoped_generation =
            settled_region_generation.load(std::memory_order_acquire);
        if (scoped_generation != 0) {
            const rm::android::Rect scoped_region{
                settled_region_x.load(std::memory_order_relaxed),
                settled_region_y.load(std::memory_order_relaxed),
                settled_region_width.load(std::memory_order_relaxed),
                settled_region_height.load(std::memory_order_relaxed)};
            const bool intersects = use_full_scene_gate
                ? differ.full_frame_change_intersects(scoped_region)
                : rm::android::damage_intersects_region(damage, scoped_region);
            if (intersects && scoped_generation ==
                    settled_region_generation.load(std::memory_order_acquire)) {
                settled_region_activity_ns.store(steady_now_ns(),
                                                 std::memory_order_release);
            }
        }
        bool exact_small_partial = false;
        if (use_full_scene_gate) {
            const bool semantic_scene_operation = force_refresh ||
                exact_cleanup_frame || animation_probe_frame ||
                !ink_cleanup.empty();
            const auto panel_scene = backend->panel_queue();
            const bool same_clean_scene_scheduled =
                full_scene_delta.scene_identity != 0 &&
                ((panel_scene.executing &&
                  panel_scene.executing_scene_identity ==
                      full_scene_delta.scene_identity &&
                  panel_scene.executing_mode ==
                      rm::android::UpdateMode::color_full) ||
                 (panel_scene.pending &&
                  panel_scene.pending_scene_identity ==
                      full_scene_delta.scene_identity &&
                  panel_scene.pending_mode ==
                      rm::android::UpdateMode::color_full));
            bool returned_to_clean_glass =
                !semantic_scene_operation &&
                full_scene_delta.visible_change() &&
                last_completed_full_scene_generation != 0 &&
                last_completed_full_scene_identity ==
                    full_scene_delta.scene_identity &&
                last_completed_mode == rm::android::UpdateMode::color_full &&
                (!panel_scene.executing ||
                 panel_scene.executing_scene_identity ==
                     full_scene_delta.scene_identity);
            // If the only newer work is still replaceable, cancel it before
            // declaring that the candidate has returned to the clean scene on
            // glass. Semantic cleanup debt is retained and receives the newest
            // frame instead; it exists to clean pigment, not merely pixels.
            if (returned_to_clean_glass && panel_scene.pending &&
                panel_scene.pending_scene_identity !=
                    full_scene_delta.scene_identity) {
                if (panel_scene.pending_mode ==
                        rm::android::UpdateMode::color_full &&
                    panel_scene.pending_full_refresh_cause ==
                        rm::android::FullRefreshCause::none) {
                    static_cast<void>(backend->cancel_pending_refresh(
                        rm::android::FullRefreshCause::none));
                } else if (panel_scene.pending_mode !=
                           rm::android::UpdateMode::color_full) {
                    static_cast<void>(backend->cancel_pending_latest());
                } else {
                    returned_to_clean_glass = false;
                }
            }
            if (returned_to_clean_glass && panel_scene.full_refresh_owed &&
                panel_scene.owed_full_refresh_cause ==
                    rm::android::FullRefreshCause::none) {
                static_cast<void>(backend->cancel_pending_refresh(
                    rm::android::FullRefreshCause::none));
            } else if (returned_to_clean_glass && panel_scene.full_refresh_owed) {
                returned_to_clean_glass = false;
            }
            std::vector<rm::android::Rect> exact_small_damage;
            std::uint64_t exact_small_damage_pixels = 0;
            const bool small_pixel_candidate = !semantic_scene_operation &&
                full_scene_delta.rgb_changed_pixels != 0 &&
                !full_scene_delta.changed_target_has_color &&
                full_gpu_small_partial_max_pixels != 0 &&
                full_scene_delta.rgb_changed_pixels <=
                    full_gpu_small_partial_max_pixels;
            if (small_pixel_candidate) {
                exact_small_damage = differ.full_frame_changed_damage();
                exact_small_damage_pixels = rm::android::damage_area(
                    exact_small_damage,
                    static_cast<std::int32_t>(rm::android::kDisplayWidth),
                    static_cast<std::int32_t>(rm::android::kDisplayHeight));
            }
            exact_small_partial = small_pixel_candidate &&
                !exact_small_damage.empty() &&
                exact_small_damage_pixels <=
                    kLowDriftSmallUpdateMaxDamagePixels;
            const auto gate_outcome =
                !full_scene_delta.visible_change()
                    ? rm::android::FullSceneGateOutcome::identical
                : !semantic_scene_operation && same_clean_scene_scheduled
                    ? rm::android::FullSceneGateOutcome::already_scheduled
                : returned_to_clean_glass
                    ? rm::android::FullSceneGateOutcome::returned_to_glass
                : exact_small_partial
                    ? rm::android::FullSceneGateOutcome::small_partial
                    : rm::android::FullSceneGateOutcome::admitted;
            metrics.record_full_scene_gate(
                full_scene_delta.rgb_changed_pixels,
                full_scene_delta.ignored_byte_changed_pixels,
                full_scene_delta.maximum_rgb_delta, gate_outcome);
            if (gate_outcome ==
                    rm::android::FullSceneGateOutcome::already_scheduled ||
                gate_outcome ==
                    rm::android::FullSceneGateOutcome::returned_to_glass) {
                std::cerr << "color #6 scene held: reason="
                          << (gate_outcome ==
                                      rm::android::FullSceneGateOutcome::already_scheduled
                                  ? "already-scheduled" : "returned-to-clean-glass")
                          << " rgb_changed_pixels="
                          << full_scene_delta.rgb_changed_pixels
                          << " scene_identity="
                          << full_scene_delta.scene_identity
                          << " generation=" << full_scene_delta.generation
                          << '\n';
                return true;
            }
            if (exact_small_partial) {
                const auto& bounds = full_scene_delta.bounds;
                damage = std::move(exact_small_damage);
                std::cerr << "color #6 exact small partial:"
                          << " rgb_changed_pixels="
                          << full_scene_delta.rgb_changed_pixels
                          << " damage_pixels=" << exact_small_damage_pixels
                          << " damage_rects=" << damage.size()
                          << " ignored_byte_changed_pixels="
                          << full_scene_delta.ignored_byte_changed_pixels
                          << " target_has_color="
                          << (full_scene_delta.changed_target_has_color ? 1 : 0)
                          << " maximum_rgb_delta="
                          << static_cast<unsigned>(
                                 full_scene_delta.maximum_rgb_delta)
                          << " bounds=" << bounds.x << ',' << bounds.y << ' '
                          << bounds.width << 'x' << bounds.height
                          << " generation=" << full_scene_delta.generation
                          << '\n';
            }
        }
        if (force_refresh) {
            policy.reset_after_resume();
            if (damage.empty()) {
                damage.push_back({0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                                 static_cast<std::int32_t>(rm::android::kDisplayHeight)});
            }
        }
        // The worker already observed qualifying screen debt, input idle, an
        // empty panel queue and a quiet frame endpoint before requesting this
        // semantic composition. Drive that exact frame with the final waveform
        // directly; presenting it once in colour and then replaying it through
        // color-full was both the extra flicker and the extra quiet-window delay.
        if (exact_cleanup_frame && damage.empty()) {
            damage.push_back({0, 0,
                              static_cast<std::int32_t>(rm::android::kDisplayWidth),
                              static_cast<std::int32_t>(rm::android::kDisplayHeight)});
        }
        // The probe is itself the screen-content endpoint. A changed exact
        // snapshot is another animation frame and is shown with mono-fast;
        // an identical snapshot has no differ damage, but that identity is the
        // evidence which earns one full clean of the canonical scene.
        if (animation_probe_frame && damage.empty()) {
            damage.push_back({0, 0,
                              static_cast<std::int32_t>(rm::android::kDisplayWidth),
                              static_cast<std::int32_t>(rm::android::kDisplayHeight)});
        }
        // The exact tail may compare equal outside its final delta, but every
        // region shown through mono-fast during a real scroll still needs one
        // terminal quality waveform. Force that session region into this
        // presentation without widening it to the tail's full-panel hint.
        if (motion_quality_settle && !motion_settle_damage.empty()) {
            damage.insert(damage.end(), motion_settle_damage.begin(),
                          motion_settle_damage.end());
            damage = rm::android::normalize_damage(damage);
            // Fast frames deliberately skip colour classification. The exact
            // terminal frame has now repaired the canonical copy, so classify
            // the moved region once before choosing its quality waveform.
            differ.reclassify(motion_settle_damage);
        }
        if (damage.empty()) return true;
        auto effective_hints = content_hints & ~rm::android::hint_color;
        if (differ.changed_content_has_color()) effective_hints |= rm::android::hint_color;
        // Classify from the producer's declared damage, before TileDiffer's
        // tile rounding can pull the application's top rows into the strip.
        // The bit is host-internal, so anything a guest set was cleared above.
        const bool producer_status_bar_only = rm::android::damage_is_status_bar_only(
            effective_damage_hint, policy_config.status_bar_height_pixels);
        if (producer_status_bar_only) effective_hints |= rm::android::hint_status_bar_only;
        policy.set_transient_override(
            static_cast<rm::android::PolicyOverride>(transient_override.load()));
        const auto repair_mode = rm::android::exact_repair_mode(
            static_cast<rm::android::PolicyOverride>(transient_override.load()),
            policy.override_mode(), differ.content_has_color(damage));
        const auto motion_quality_mode = rm::android::motion_settle_mode(
            static_cast<rm::android::PolicyOverride>(transient_override.load()),
            policy.override_mode(), differ.content_has_color(motion_settle_damage),
            motion_ghost_flash);
        auto decision = animation_probe_frame
            ? rm::android::large_animation_probe_decision(
                  full_scene_delta.visible_change(),
                  full_gpu_animation_quiet_ns)
            : motion_quality_settle
            ? rm::android::PolicyDecision{motion_quality_mode, false, 0, false}
            : motion_fast_frame
                ? rm::android::PolicyDecision{
                      rm::android::UpdateMode::mono_fast, false, 0, false}
                : exact_repair
                ? rm::android::PolicyDecision{repair_mode, false, 0, false}
                : policy.decide(effective_hints, damage, timestamp_ns,
                                established_animation);
        if (complete_scan_frame && established_animation &&
            decision.defer_for_settle) {
            decision.settle_delay_ns = std::max(
                decision.settle_delay_ns, full_gpu_animation_quiet_ns);
        }
        const auto pinned_mode = policy.override_update_mode();
        const bool pinned_color_path = pinned_mode &&
            (*pinned_mode == rm::android::UpdateMode::color ||
             *pinned_mode == rm::android::UpdateMode::color_full);
        const bool color_destination = pinned_color_path ||
            (effective_hints & rm::android::hint_color) != 0;
        if (exact_cleanup_frame) {
            decision = {
                rm::android::UpdateMode::color_full, false, 0, true,
                activity_exact_cleanup_frame
                    ? rm::android::FullRefreshCause::activity_debt
                    : rm::android::FullRefreshCause::reader_debt};
        } else {
            decision = rm::android::constrain_color_destination(
                decision, color_destination, motion_fast_frame);
        }
        // Color #6 cleans material scenes that come to rest on the glass; no
        // partial waveform leaves those scenes as clean. The bounded exact
        // small-update path above is intentionally different: it keeps clocks
        // live without buying a whole-panel flash. An application launch is
        // also not at rest. Its stages arrive seconds apart, so cleaning each
        // one bought a flash per loading stage - a Kindle cold start measured
        // seven. While the foreground ledger says this transition is still
        // assembling its first screen, deposit the stage with the non-flashing
        // waveform and let the ledger's settled endpoint clean once.
        //
        // Only that ordinary "clean what settled" decision is downgraded. A
        // cleanup endpoint, a manual or resume refresh, a mode change and the
        // terminal pass that ends a scroll all carry an explicit cause and
        // keep their clean.
        const bool activity_loading_stage =
            activity_refresh.active() && activity_refresh.cleans() == 0 &&
            full_gpu_launch_deposit_until_ns != 0 &&
            total_begin < full_gpu_launch_deposit_until_ns;
        const bool transition_loading_stage =
            full_gpu_transition_deposit.active(total_begin);
        const bool loading_stage = complete_scan_frame && !motion_quality_settle &&
            (activity_loading_stage || transition_loading_stage);
        const bool trivial_change = complete_scan_frame && !motion_quality_settle &&
            full_gpu_clean_minimum_pixels != 0 &&
            full_scene_delta.rgb_changed_pixels != 0 &&
            full_scene_delta.rgb_changed_pixels <
                full_gpu_clean_minimum_pixels;
        if (decision.mode == rm::android::UpdateMode::color_full &&
            decision.full_refresh_cause == rm::android::FullRefreshCause::none &&
            (loading_stage || trivial_change || exact_small_partial)) {
            decision.mode = exact_small_partial
                ? (differ.content_has_color(damage)
                       ? rm::android::UpdateMode::color
                       : rm::android::UpdateMode::mono_quality)
                : ((effective_hints & rm::android::hint_color) != 0
                       ? rm::android::UpdateMode::color
                       : rm::android::UpdateMode::mono_quality);
            decision.automatic_full_refresh = false;
            if (transition_loading_stage) {
                std::cerr << "color #6 transition deposit: sequence=" << sequence
                          << " generation="
                          << full_gpu_transition_deposit.generation()
                          << " mode="
                          << rm::android::update_mode_name(decision.mode)
                          << " rgb_changed_pixels="
                          << full_scene_delta.rgb_changed_pixels << '\n';
            }
        }
        if (decision.mode == rm::android::UpdateMode::color_full &&
            !differ.is_exact() && !require_exact_scan) {
            // Quill's full-colour operation drives the entire panel even when
            // the policy was triggered by a tiny damage region. Repair the
            // canonical snapshot from this still-owned DMA-BUF before that
            // happens. Otherwise pixels omitted by an earlier producer hint
            // are replayed from an older frame and show up as missing patches
            // in image-heavy content. The same trust rule as the scan above:
            // an ordinary frame that trips a debt refresh may not rewrite the
            // retained-bar bands.
            auto corrections = complete_scene
                ? differ.changed_exact(frame, source_stride, pixel_format)
                : differ.changed(frame, {}, source_stride, content_band_top,
                                 content_band_bottom, pixel_format);
            if (!complete_scene) exact_audit_owed = true;
            diff_end = steady_now_ns();
            if (!corrections.empty()) {
                last_canonical_change_ns.store(
                    diff_end, std::memory_order_release);
                if (rm::android::damage_rearms_settled_full_refresh(
                        corrections, {}, content_band_top,
                        content_band_bottom, settled_full_rearm_pixels)) {
                    last_settled_content_change_ns.store(
                        diff_end, std::memory_order_release);
                }
                const auto corrected_pixels = rm::android::damage_area(
                    corrections,
                    static_cast<std::int32_t>(rm::android::kDisplayWidth),
                    static_cast<std::int32_t>(rm::android::kDisplayHeight));
                metrics.record_pre_refresh_repair(corrected_pixels);
                std::cerr << "canonical audit: repaired " << corrected_pixels
                          << " pixels outside producer damage before color-full\n";
                damage.insert(damage.end(), corrections.begin(), corrections.end());
                damage = rm::android::normalize_damage(damage);
            }
            request_exact_audit = false;
            std::fill(hinted_tiles_since_exact.begin(),
                      hinted_tiles_since_exact.end(), 0);
        }
        if (decision.mode == rm::android::UpdateMode::color_full &&
            !decision.defer_for_settle) {
            // Quill's color_full operation always drives the complete panel.
            // Copy the complete canonical frame too; passing only the moved
            // region would make the full waveform replay stale panel-buffer
            // pixels outside that region.
            //
            // This holds for every whole-panel waveform, not only the motion
            // ghost flash it was first written for. A refresh earned by any
            // other cause carried just its own damage, so the panel was driven
            // through a complete colour cycle while the regions outside that
            // damage replayed whatever the panel buffer still held - which is
            // heaviest exactly where the host deliberately stops sending
            // pixels, the retained system bars, and got worse the more often
            // such a refresh was earned.
            damage = {{0, 0,
                       static_cast<std::int32_t>(rm::android::kDisplayWidth),
                       static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
        }
        // The differ's 32-pixel tiles straddle both bar edges (the status bar
        // ends and the taskbar begins mid-tile), so an application repaint in
        // a boundary tile emits rectangles that re-drive a sliver of bar
        // pixels with the application's waveform - the bars visibly flicker
        // along with content they are not part of, on every nearby content
        // change. When the producer itself declared no bar damage, clip the
        // presentation to the content band: bar pixels are then driven only
        // by operations genuinely about the bars, or by a full refresh.
        // A complete-scan mode has no bounded producer hint to reason about:
        // every rectangle here was proven different against the canonical
        // copy, so a bar rectangle means bar pixels really changed. Clipping
        // it away would strand the clock until the next whole-panel cleanup.
        if (!complete_scan_frame && !force_refresh && !exact_repair &&
            !motion_fast_frame &&
            !motion_quality_settle &&
            decision.mode != rm::android::UpdateMode::color_full &&
            !rm::android::damage_declares_system_strips(
                effective_damage_hint, content_band_top, content_band_bottom)) {
            rm::android::clip_damage_to_content_band(damage, content_band_top,
                                                     content_band_bottom);
            if (damage.empty()) return true;
        }
        // The real status-bar redraw is rounded to a 64-pixel differ
        // tile. When the producer proves that the transaction belongs only to
        // that bar, do not drive the 12 rows of unchanged application content
        // below it. Before this clamp every minute tick produced two vendor
        // operations, one of them needlessly re-driving the app background.
        if (producer_status_bar_only &&
            decision.mode != rm::android::UpdateMode::color_full &&
            content_band_top > 0) {
            rm::android::clip_damage_to_content_band(
                damage, 0, content_band_top);
            if (damage.empty()) return true;
        }
        // Diagnostic: every presentation whose differ output still reaches a
        // bar band, with its format and the producer's own declaration, so
        // spontaneous bar drives can be attributed rather than theorized.
        if (log_strips &&
            rm::android::damage_touches_system_strips(damage, content_band_top,
                                                      content_band_bottom)) {
            std::string line = "strip-drive: seq=" + std::to_string(sequence) +
                " fmt=" + std::to_string(static_cast<int>(pixel_format)) +
                " exact=" + std::to_string(exact_repair ? 1 : 0) + " hint=";
            for (const auto& rect : effective_damage_hint) {
                line += '[' + std::to_string(rect.x) + ',' +
                        std::to_string(rect.y) + ' ' +
                        std::to_string(rect.width) + 'x' +
                        std::to_string(rect.height) + ']';
            }
            std::cerr << line << '\n';
        }
        if (!motion_fast_frame && !motion_quality_settle && !decision.defer_for_settle) {
            // A stray frame right after an interaction (a clock tick is
            // enough) used to cancel the pending settled requalify outright,
            // leaving everything the interaction had flattened grey until
            // unrelated updates happened to rewrite it. Only regions that
            // actually lost colour are worth absorbing into this present -
            // that repaint must happen promptly and costs a colour pass
            // anyway. A pending mono requalify stays scheduled instead: it is
            // a cheap waveform-only re-swap, and running it a beat later, when
            // things are quiet, costs nothing in correctness and keeps 14 MiB
            // copies off the path that SurfaceFlinger is blocked on.
            if (animation_probe_frame) {
                // The stable exact response fulfills every animation settle
                // accumulated while the probe was in flight. Keeping one of
                // those jobs would ask for another exact frame immediately
                // after this clean and manufacture a duplicate flash.
                deferred.cancel();
            } else if (auto leftover = deferred.cancel_and_take()) {
                const bool automatic =
                    policy.override_mode() == rm::android::PolicyOverride::automatic &&
                    static_cast<rm::android::PolicyOverride>(transient_override.load()) ==
                        rm::android::PolicyOverride::automatic;
                if (automatic && differ.content_has_color(leftover->damage)) {
                    const bool decided_mono =
                        decision.mode == rm::android::UpdateMode::mono_fast ||
                        decision.mode == rm::android::UpdateMode::mono_quality;
                    if (decided_mono) decision.mode = rm::android::UpdateMode::color;
                    damage.insert(damage.end(), leftover->damage.begin(),
                                  leftover->damage.end());
                    damage = rm::android::normalize_damage(damage);
                } else {
                    deferred.schedule(std::move(leftover->damage), leftover->mode, sequence,
                                      kSettleRescheduleNs, leftover->motion_terminal,
                                      leftover->wait_for_panel_quiet);
                }
            }
        }
        auto applied_mode = decision.defer_for_settle
            ? rm::android::UpdateMode::mono_fast : decision.mode;
        // Isolated SystemUI and clock transactions still need to reach glass,
        // but they do not need a colour settle. Keep their source colour bytes
        // intact and use the vendor's ordinary UI-class partial. Unlike the old
        // damage policy, this never suppresses a frame and never trusts a small
        // producer hint to clean the panel. Interactive, queued, semantic,
        // large and full updates remain on their selected paths.
        const auto small_update_pixels = rm::android::damage_area(
            damage,
            static_cast<std::int32_t>(rm::android::kDisplayWidth),
            static_cast<std::int32_t>(rm::android::kDisplayHeight));
        const auto panel_before_small_update = backend->panel_queue();
        const bool no_interactive_hint =
            (effective_hints & (rm::android::hint_interactive |
                                rm::android::hint_animation |
                                rm::android::hint_ink)) == 0;
        const bool panel_idle_for_unverified_small_update =
            !panel_before_small_update.executing &&
            !panel_before_small_update.pending &&
            !panel_before_small_update.full_refresh_owed;
        const bool isolated_small_update =
            applied_mode == rm::android::UpdateMode::color &&
            small_update_pixels != 0 &&
            small_update_pixels <= kLowDriftSmallUpdateMaxDamagePixels &&
            !force_refresh && !exact_cleanup_frame && !exact_repair &&
            !motion_fast_frame && !motion_quality_settle &&
            !motion_ghost_flash && !animation_probe_frame &&
            ink_cleanup.empty() &&
            decision.full_refresh_cause ==
                rm::android::FullRefreshCause::none &&
            // A complete RGB scan proves exact_small_partial is neutral and
            // bounded, so it may safely retain the Mono actuator behind an
            // executing full refresh. Requiring an idle queue here turned the
            // refresh button's disappearing pressed state back into Content;
            // that one redundant partial armed the vendor's 30-second PMODE
            // and darkened every colour after an otherwise clean refresh.
            (exact_small_partial ||
             (panel_idle_for_unverified_small_update &&
              (producer_status_bar_only || no_interactive_hint)));
        if (isolated_small_update) {
            applied_mode = rm::android::UpdateMode::ui_preserve_color;
            std::cerr << "low-drift small update: waveform="
                      << rm::android::update_mode_name(applied_mode)
                      << " pixels=" << small_update_pixels
                      << " source="
                      << (producer_status_bar_only ? "status-bar"
                          : exact_small_partial ? "complete-scan"
                                                : "idle-content")
                      << " sequence=" << sequence << '\n';
        }
        const auto diff_ns = diff_end - diff_begin;
        // HWC's exact tail is the sole terminal quality pass for motion.
        // Scheduling the ordinary policy refresher here would race it.
        const bool settle_deferred = decision.defer_for_settle &&
            !motion_fast_frame && !motion_quality_settle;
        const bool wait_for_panel_quiet = settle_deferred &&
            complete_scan_frame &&
            (established_animation || animation_probe_frame);
        const auto settled_mode = decision.mode;
        const auto settle_delay_ns = decision.settle_delay_ns;
        const bool automatic_full_refresh = decision.automatic_full_refresh;
        const auto content_pixels = rm::android::damage_area_in_content_band(
            damage, content_band_top, content_band_bottom);
        const bool reader_page_candidate = reader_refresh.enabled() &&
            content_pixels >= reader_refresh.minimum_content_pixels() &&
            !exact_cleanup_frame && !motion_fast_frame &&
            !motion_quality_settle &&
            applied_mode != rm::android::UpdateMode::color_full;
        const auto activity_cleanup_generation = activity_refresh.generation();
        const auto activity_cleanup_debt_pixels = activity_refresh.changed_pixels();
        const auto activity_cleanup_presents = activity_refresh.presents();
        const auto activity_cleanup_substantive_presents =
            activity_refresh.substantive_presents();
        const auto activity_cleanup_quiet_ms = activity_refresh.last_content_ns() != 0 &&
                total_begin >= activity_refresh.last_content_ns()
            ? (total_begin - activity_refresh.last_content_ns()) / 1'000'000ULL
            : 0;
        // Attribution for this frame, meaningful only if it ends up applying a
        // whole-panel waveform.
        const auto full_refresh_cause =
            motion_ghost_flash ? rm::android::FullRefreshCause::motion_debt
            : force_refresh ? rm::android::FullRefreshCause::manual
            : decision.full_refresh_cause;
        const auto requested_cleanup_method =
            complete_scan_frame
                ? full_gpu_cleanup
                : exact_cleanup_frame && exact_cleanup_request
                ? exact_cleanup_request->method
                : rm::android::PanelCleanupMethod::color_full;
        const auto frame_scene_generation = use_full_scene_gate
            ? full_scene_delta.generation : 0;
        const auto frame_scene_identity = use_full_scene_gate
            ? full_scene_delta.scene_identity : 0;
        const auto frame_replaceable_guard_ns =
            use_full_scene_gate &&
                    applied_mode == rm::android::UpdateMode::color_full &&
                    full_refresh_cause == rm::android::FullRefreshCause::none
                ? full_gpu_transition_commit_guard_ns
                : 0;
        // At this point every guest pixel needed by the presentation has been
        // consumed into TileDiffer's cacheable canonical frame. The closure
        // copies that complete frame into one of the panel owner's two bounded
        // host slots. It never waits for Quill; FrameServer can consequently
        // end DMA-BUF ownership and ACK while the panel thread works in
        // parallel, and a newer pending slot can replace an older one.
        // This callback outlives prepare_frame, so its per-frame parameters
        // must be captured by value rather than through the reference default.
        post_ack_present = [&, damage = std::move(damage),
                            pixel_format = canonical_pixel_format, applied_mode,
                            sequence, timestamp_ns, content_hints, present_flags,
                            acquire_wait_ns, guest_copy_ns, deferred_frame, force_refresh,
                            settle_deferred, settled_mode, settle_delay_ns, diff_ns,
                            wait_for_panel_quiet,
                            hinted_rects, hinted_pixels, motion_quality_settle,
                            automatic_full_refresh,
                            reader_page_candidate,
                            exact_cleanup_frame,
                            activity_exact_cleanup_frame,
                            reader_exact_cleanup_frame,
                            requested_cleanup_method,
                            producer_status_bar_only,
                            full_refresh_cause,
                            activity_cleanup_generation,
                            activity_cleanup_debt_pixels,
                            activity_cleanup_presents,
                            activity_cleanup_substantive_presents,
                            activity_cleanup_quiet_ms,
                            frame_interaction_generation,
                            frame_reader_interaction_generation,
                            animation_probe_frame,
                            frame_scene_generation,
                            frame_scene_identity,
                            frame_replaceable_guard_ns,
                            total_begin](std::string& present_error) mutable -> bool {
            const auto backend_begin = steady_now_ns();
            // The endpoint request was admitted while input was idle, but a
            // new touch can begin during buffer mapping and exact comparison.
            // Do not flash under that new interaction; the acknowledged frame
            // has repaired the canonical copy and the worker will request a
            // newer endpoint after input becomes idle again.
            if (exact_cleanup_frame &&
                (ink_stroke_active.load(std::memory_order_acquire) ||
                 touch_finger_down.load(std::memory_order_acquire) ||
                 touch_drag_active.load(std::memory_order_acquire))) {
                std::cerr << "exact cleanup endpoint superseded by input: cause="
                          << rm::android::full_refresh_cause_name(
                                 full_refresh_cause)
                          << " generation="
                          << (activity_exact_cleanup_frame
                                  ? activity_cleanup_generation
                                  : reader_refresh.generation())
                          << '\n';
                return true;
            }
            // The input thread can begin a drag while this frame is between
            // admission and its post-ACK panel enqueue. Such a frame has
            // already been consumed safely, but it belongs to the pre-drag
            // image and must not become the new panel pending slot after the
            // interaction canceled that slot. Preserve its damage for the
            // next current frame and leave the existing glass undisturbed.
            const auto drag_started = touch_drag_started_ns.load(
                std::memory_order_acquire);
            if (latest_motion_enabled &&
                touch_drag_active.load(std::memory_order_acquire) &&
                drag_started != 0 && timestamp_ns < drag_started) {
                canceled_panel_damage.insert(canceled_panel_damage.end(),
                                             damage.begin(), damage.end());
                canceled_panel_damage =
                    rm::android::normalize_damage(canceled_panel_damage);
                if (force_refresh) refresh_requested = true;
                metrics.record_motion_skip();
                return true;
            }
            std::vector<rm::android::InkEventWire> overlay;
            {
                std::lock_guard lock(ink_overlay_mutex);
                overlay = ink_overlay.reconcile(timestamp_ns, content_hints,
                                                steady_now_ns());
            }
            // TileDiffer has already copied every changed visible row out of
            // write-combined guest memory. enqueue_latest performs one
            // cache-to-cache complete-frame copy into a slot which cannot be
            // mutated while Quill owns it. The terminal bit makes the single
            // post-fling quality repair sticky if another quiet frame replaces
            // it; a new drag cancels it explicitly before enqueueing.
            const auto generation =
                frame_interaction_generation;
            const bool queue_panel_now = !motion_quality_settle;
            if (queue_panel_now) {
                bool panel_queued = false;
                const bool panel_accepted = backend->enqueue_latest(
                        differ.last_frame(), damage, pixel_format, applied_mode,
                        sequence, overlay, false, automatic_full_refresh, generation,
                        present_error, &panel_queued, color_adjustment,
                        make_panel_context(
                            producer_status_bar_only, full_refresh_cause,
                            applied_mode == rm::android::UpdateMode::color_full
                                ? requested_cleanup_method
                                : rm::android::PanelCleanupMethod::none,
                            reader_page_candidate,
                            frame_reader_interaction_generation,
                            frame_scene_generation,
                            frame_scene_identity,
                            frame_replaceable_guard_ns));
                if (!panel_accepted)
                    return false;
                // Launch/page endpoints follow canonical app progress, not
                // Quill completion latency. A newer pending snapshot may
                // replace this one before it reaches glass; that is the useful
                // coalescing path, because the exact full pass consumes the
                // newest complete SurfaceFlinger composition.
                if (applied_mode == rm::android::UpdateMode::color_full)
                    policy.mark_full_refresh_pending();
                if (activity_exact_cleanup_frame) {
                    activity_refresh.mark_pending(total_begin);
                    std::cerr << "waveform "
                              << (panel_queued ? "queued" : "owed")
                              << ": color-full (foreground activity debt, generation="
                              << activity_cleanup_generation << " debt_pixels="
                              << activity_cleanup_debt_pixels << " presents="
                              << activity_cleanup_presents
                              << " substantive_presents="
                              << activity_cleanup_substantive_presents
                              << " quiet_ms="
                              << activity_cleanup_quiet_ms
                              << " cleanup="
                              << rm::android::panel_cleanup_method_name(
                                     requested_cleanup_method)
                              << " exact_endpoint=1)\n";
                } else if (reader_exact_cleanup_frame) {
                    reader_refresh.mark_pending();
                    std::cerr << "waveform "
                              << (panel_queued ? "queued" : "owed")
                              << ": color-full (reader page debt, generation="
                              << reader_refresh.generation() << " pages="
                              << reader_refresh.pages_since_clean()
                              << " threshold=" << reader_refresh.refresh_pages()
                              << " cleanup="
                              << rm::android::panel_cleanup_method_name(
                                     requested_cleanup_method)
                              << " exact_endpoint=1)\n";
                }
                if (!panel_queued) {
                    // A stale-generation full request remains an obligation in
                    // the owner and will be promoted onto the next eligible
                    // exact frame; do not manufacture duplicate flashes.
                    if (force_refresh &&
                        applied_mode != rm::android::UpdateMode::color_full)
                        refresh_requested = true;
                    metrics.record_motion_skip();
                    return true;
                }
            } else {
                // The exact tail repairs TileDiffer immediately but remains a
                // cancellable quality job for one final guard window. A new
                // drag can now invalidate it before Quill begins; formerly it
                // entered the non-preemptible panel owner as soon as the exact
                // frame arrived and the next gesture queued behind it.
                deferred.schedule(damage, applied_mode, sequence, repair_guard_ns, true);
            }
            const auto backend_end = steady_now_ns();
            if (queue_panel_now) {
                ++present_epoch;
            }
            if (settle_deferred &&
                (!animation_exact_probe_pending || animation_probe_frame))
                deferred.schedule(damage, settled_mode, sequence, settle_delay_ns,
                                  false, wait_for_panel_quiet);
            std::uint64_t pixels = 0;
            for (const auto& rect : damage)
                pixels += static_cast<std::uint64_t>(rect.width) * rect.height;
            const auto now = steady_now_ns();
            metrics.record_frame({
                (present_flags & rm::android::present_flag_direct_fd) != 0,
                deferred_frame,
                damage.size(),
                pixels,
                hinted_rects,
                hinted_pixels,
                timestamp_ns <= now ? now - timestamp_ns : 0,
                acquire_wait_ns,
                guest_copy_ns,
                diff_ns,
                backend_end - backend_begin,
                now - total_begin,
            });
            ++received;
            return true;
        };
        return true;
    };

    // Host-owned delayed frames have no guest allocation to release, so they
    // use the same preparation logic and run the resulting presentation
    // closure synchronously under present_mutex.
    const auto present_frame = [&](std::span<const std::byte> frame, std::uint64_t sequence,
                                   std::uint64_t timestamp_ns, std::uint32_t content_hints,
                                   rm::android::PixelFormat pixel_format,
                                   std::uint32_t source_stride,
                                   std::span<const rm::android::Rect> damage_hint,
                                   std::uint32_t present_flags,
                                   std::uint64_t acquire_wait_ns,
                                   std::uint64_t guest_copy_ns,
                                   bool deferred_frame, bool force_refresh,
                                   std::string& callback_error) -> bool {
        PostAckPresent presentation;
        bool ignored_exact_audit = false;
        // Host-owned delayed frames were stored from guest packets; their
        // stored hints still say whether the guest composed them for repair.
        const bool wire_verified_full =
            (content_hints & (rm::android::hint_exact_repair |
                              rm::android::hint_force_full)) != 0;
        if (!prepare_frame(frame, sequence, timestamp_ns, content_hints, pixel_format,
                           source_stride, damage_hint, present_flags, acquire_wait_ns,
                           guest_copy_ns, deferred_frame, force_refresh, false, false, false,
                           false, false, {},
                           interaction_generation.load(std::memory_order_acquire),
                           reader_interaction_generation.load(
                               std::memory_order_acquire),
                           wire_verified_full,
                           ignored_exact_audit,
                           presentation))
            return false;
        return !presentation || presentation(callback_error);
    };

    // Renders a frame that was held back by the post-action delay, but only if
    // no newer frame reached the panel meanwhile (epoch unchanged).
    DeferredPresenter deferred_present(
        [&](std::span<const std::byte> frame, std::uint64_t sequence, std::uint64_t timestamp_ns,
            std::uint32_t content_hints, rm::android::PixelFormat pixel_format,
            std::uint32_t source_stride,
            std::span<const rm::android::Rect> damage, std::uint32_t present_flags,
            std::uint64_t acquire_wait_ns, std::uint64_t guest_copy_ns,
            std::uint64_t epoch_at_schedule) {
            std::lock_guard lock(present_mutex);
            // pause() normally catches a pending delayed frame at pen-down.
            // If its timer had already popped the job, this final check keeps
            // it from entering Quill ahead of predictive ink.
            if (ink_stroke_active.load(std::memory_order_relaxed)) return;
            if (present_epoch != epoch_at_schedule) return; // superseded by a fresh frame
            std::string error;
            if (!present_frame(frame, sequence, timestamp_ns, content_hints, pixel_format,
                               source_stride, damage, present_flags,
                               acquire_wait_ns, guest_copy_ns,
                               true, false, error))
                std::cerr << "delayed present: " << error << '\n';
        });

    const auto maybe_progress_startup_gate = [&]() {
        // A container can restart while displayd remains alive. The startup
        // gate re-arms by creating its lifetime marker and waking SIGUSR2;
        // enter here as well as during process startup so both paths share the
        // same one-frame/input contract.
        if (!startup_gate_active &&
            ::access(options.startup_gate_active.c_str(), F_OK) == 0 &&
            ::access(options.startup_ready.c_str(), F_OK) != 0) {
            std::lock_guard lock(present_mutex);
            deferred.cancel();
            deferred_present.cancel();
            if (!enter_startup_gate()) {
                std::cerr << "displayd-startup-gate: cannot paint the loading frame\n";
                running = false;
            }
            return;
        }
        if (!startup_gate_active ||
            ::access(options.startup_ready_request.c_str(), F_OK) != 0)
            return;

        const auto quiet_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                options.startup_quiet).count());

        std::lock_guard lock(present_mutex);
        // Never wait for Quill on this thread (or with present_mutex held).
        // The final full refresh can take longer than HWC's one-second ACK
        // deadline. Keep consuming/acknowledging frames throughout that pass;
        // only its owner-thread completion may release the input gate.
        if (startup_panel_completion) {
            if (startup_panel_completion->wait_for(std::chrono::milliseconds(0)) !=
                std::future_status::ready)
                return;
            const auto completed = startup_panel_completion->get();
            startup_panel_completion.reset();
            if (!completed.success ||
                startup_release_client_generation != startup_client_generation) {
                backend->set_output_suppressed(true);
                startup_exact_repaint_requested = false;
                startup_exact_frame_seen = false;
                startup_exact_frame_seen_ns = 0;
                std::cerr << "displayd-startup-gate: final Home repaint retry: "
                          << (completed.success ? "frame client changed during clean"
                                                : completed.error) << '\n';
                return;
            }
            drain_panel_completions();
            startup_final_clean_completed_ns.store(
                completed.completed_ns, std::memory_order_release);
            // Attribute the clean to the immutable scene it actually carried,
            // not to later content ingested while that waveform was running.
            startup_final_clean_content_activity_ns.store(
                startup_release_content_activity_ns, std::memory_order_release);
            ++present_epoch;
            startup_panel_released = true;
            std::cerr << "displayd-startup-gate: final exact Home frame reached glass\n";
        }
        if (startup_panel_released) {
            std::string marker_error;
            if (!write_runtime_marker_atomic(options.startup_ready, marker_error)) {
                std::cerr << "displayd-startup-gate: " << marker_error << '\n';
                return;
            }
            static_cast<void>(::unlink(options.startup_ready_request.c_str()));
            startup_gate_active = false;
            std::cerr << "displayd-startup-gate: current-boot UI ready; input may release\n";
            return;
        }
        if (!differ.is_initialized() || !last_pixel_format) return;
        if (!startup_exact_repaint_requested) {
            if (server.supports_repaint_push()) {
                std::string repaint_error;
                if (!server.push_exact_repaint(repaint_error)) {
                    std::cerr << "displayd-startup-gate: exact repaint request deferred: "
                              << repaint_error << '\n';
                    return;
                }
                startup_exact_repaint_requested = true;
                startup_exact_frame_seen = false;
                startup_exact_frame_seen_ns = 0;
                std::cerr << "displayd-startup-gate: requested fresh exact Android frame\n";
                return;
            }
            // Mixed-version fallback. Current payloads negotiate repaint
            // push, but a safe upgrade must not leave input grabbed forever.
            startup_exact_repaint_requested = true;
            startup_exact_frame_seen = true;
            startup_exact_frame_seen_ns = steady_now_ns();
            std::cerr << "displayd-startup-gate: guest lacks exact repaint push; "
                         "using converged canonical frame\n";
        }
        if (!startup_exact_frame_seen) return;

        // The semantic Home-settled marker is what permits the exact request.
        // After its response, wait for substantive application content to be
        // quiet. Clocks, cursor blinks, and CPU-renderer pixel noise must not
        // hold the loading screen forever; a late package/role/layout change
        // still advances last_settled_content_change_ns and delays the clean.
        const auto after_exact = steady_now_ns();
        const auto latest_frame = std::max(
            startup_exact_frame_seen_ns,
            last_settled_content_change_ns.load(std::memory_order_acquire));
        if (after_exact < latest_frame || after_exact - latest_frame < quiet_ns)
            return;

        if (!startup_panel_released) {
            deferred.cancel();
            deferred_present.cancel();
            static_cast<void>(backend->cancel_pending_latest());
            rm::android::PanelJobContext context;
            context.monochrome_output = selected_monochrome_output.load(
                std::memory_order_acquire);
            context.full_refresh_cause = rm::android::FullRefreshCause::resume;
            context.cleanup_method = rm::android::PanelCleanupMethod::color_full;
            startup_release_client_generation = startup_client_generation;
            startup_release_content_activity_ns =
                last_settled_content_change_ns.load(std::memory_order_acquire);
            startup_panel_completion.emplace(backend->release_startup_frame(
                    differ.last_frame(), *last_pixel_format,
                    std::numeric_limits<std::uint64_t>::max() - 1U,
                    color_adjustment, context));
            std::cerr << "displayd-startup-gate: final exact Home frame queued; "
                         "frame ACKs remain live\n";
        }
    };

    const int ink_fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (ink_fd < 0) { std::cerr << "cannot create ink render socket\n"; return 1; }
    sockaddr_un ink_address{};
    ink_address.sun_family = AF_UNIX;
    if (options.ink_socket.size() >= sizeof(ink_address.sun_path)) return 2;
    std::memcpy(ink_address.sun_path, options.ink_socket.c_str(), options.ink_socket.size() + 1);
    ::unlink(options.ink_socket.c_str());
    timeval timeout{0, 250000};
    static_cast<void>(::setsockopt(ink_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    if (::bind(ink_fd, reinterpret_cast<const sockaddr*>(&ink_address), sizeof(ink_address)) < 0 ||
        ::chmod(options.ink_socket.c_str(), 0600) < 0) {
        std::cerr << "cannot bind ink render socket\n"; return 1;
    }
    // How long the pen must be idle before a completed stroke is handed over
    // to the app's own render. The handover repaints the stroke region, which
    // reads as a flicker under the writer's hand, so it waits for a genuine
    // pause instead of firing between strokes. 0 restores the immediate
    // handover. RM_DISPLAYD_INK_SETTLE_MS overrides.
    const std::uint64_t ink_settle_ns = [] {
        const char* value = std::getenv("RM_DISPLAYD_INK_SETTLE_MS");
        std::uint64_t settle_ms = 1500;
        if (value != nullptr) {
            char* end = nullptr;
            const auto parsed = std::strtoul(value, &end, 10);
            if (end != value) settle_ms = std::min<unsigned long>(parsed, 5000UL);
        }
        return settle_ms * 1'000'000ULL;
    }();
    // Finger and pen deferral are deliberately independent. Either contact
    // parks work and its lift wakes the worker. Finger-up then uses the
    // absolute touch deadline below; pen handoff owns its separate 1.5-second
    // release_after() schedule, so that interval can never leak into a scroll.
    const auto deferred_activity = [&ink_stroke_active, touch_hold_ns,
                                    ink_settle_ns, &last_ink_activity_ns] {
        return rm::android::deferred_activity_hold(
            steady_now_ns(),
            touch_finger_down.load(std::memory_order_acquire),
            last_touch_ns.load(std::memory_order_relaxed), touch_hold_ns,
            ink_stroke_active.load(std::memory_order_relaxed),
            last_ink_activity_ns.load(std::memory_order_relaxed), ink_settle_ns);
    };
    deferred_present.set_activity_hold(deferred_activity);
    // The cosmetic requalify pass gets the same contact treatment. Color
    // clean's animation settle has one additional gate: do not put the full
    // waveform in the owner's pending slot behind the mono-fast update. Wait
    // until that update has completed, then leave one producer quiet interval
    // for SurfaceFlinger to release any frames it accumulated behind the slow
    // panel fence. The 50-ms retry only observes panel-idle state while this
    // one-shot settle already exists; it cannot create idle display work.
    constexpr std::uint64_t kPanelBusyObserveNs = 50'000'000ULL;
    std::uint64_t animation_panel_idle_since_ns = 0;
    deferred.set_activity_hold([&](bool wait_for_panel_quiet) {
        const auto contact = deferred_activity();
        if (contact.held) {
            animation_panel_idle_since_ns = 0;
            return contact;
        }
        const auto panel = backend->panel_queue();
        return rm::android::deferred_panel_settle_hold(
            steady_now_ns(), wait_for_panel_quiet,
            frame_receive_in_flight.load(std::memory_order_acquire),
            panel.executing || panel.pending,
            last_frame_activity_ns.load(std::memory_order_acquire),
            full_gpu_animation_quiet_ns, kPanelBusyObserveNs,
            animation_panel_idle_since_ns);
    });
    const auto synchronize_ink_frame_gate = [&](rm::android::InkEventKind kind,
                                                 std::vector<rm::android::Rect> retired_damage = {}) {
        bool active = false;
        bool gate_enabled = false;
        bool explicit_commits = false;
        std::optional<std::uint64_t> committed_floor;
        std::optional<std::uint64_t> fallback_wait;
        {
            std::lock_guard lock(ink_overlay_mutex);
            active = ink_overlay.stroke_active();
            gate_enabled = ink_overlay.frame_gate_enabled();
            // While the nib is down the release decision is fixed - the frame
            // is held - and the commit floor costs a walk over every pending
            // stroke. This runs once per coalesced ink batch, so computing it
            // anyway made each batch more expensive as a sentence grew.
            if (!active) {
                explicit_commits = ink_overlay.explicit_frame_commits();
                committed_floor = ink_overlay.committed_frame_floor();
                fallback_wait = ink_overlay.fallback_wait_ns(steady_now_ns());
            }
        }
        const bool was_active = ink_stroke_active.exchange(active, std::memory_order_relaxed);
        if (was_active != active) {
            ink_activity_changed.notify_all();
            deferred_present.notify_activity_changed();
            deferred.notify_activity_changed();
        }
        if (kind == rm::android::InkEventKind::clear ||
            kind == rm::android::InkEventKind::session_start) {
            deferred_present.cancel();
            if (!retired_damage.empty()) {
                std::lock_guard present_lock(present_mutex);
                if (differ.is_initialized() && last_pixel_format) {
                    std::string cleanup_error;
                    const auto mode = differ.content_has_color(retired_damage)
                        ? rm::android::UpdateMode::color
                        : rm::android::UpdateMode::mono_fast;
                    bool panel_queued = false;
                    if (!backend->enqueue_latest(
                            differ.last_frame(), retired_damage, *last_pixel_format, mode,
                            received.load() + 1U, {}, false, false,
                            interaction_generation.load(std::memory_order_acquire),
                            cleanup_error, &panel_queued, color_adjustment,
                            make_panel_context(
                                false, rm::android::FullRefreshCause::none))) {
                        std::cerr << "ink cleanup: " << cleanup_error << '\n';
                    } else if (panel_queued) {
                        ++present_epoch;
                    }
                }
            }
            return;
        }
        if (active && gate_enabled) {
            deferred_present.pause();
            std::lock_guard present_lock(present_mutex);
            auto canceled = backend->cancel_pending_latest();
            canceled_panel_damage.insert(canceled_panel_damage.end(),
                                         canceled.begin(), canceled.end());
            canceled_panel_damage =
                rm::android::normalize_damage(canceled_panel_damage);
            return;
        }
        if (gate_enabled) {
            // Settling the stroke means swapping the host overlay for the
            // app's own render, and that repaint is visible. Doing it the
            // moment the app catches up flickers under the writer's hand
            // between strokes, so hold the finished frame until the pen has
            // actually been idle: a new stroke re-enters the pause branch
            // above and cancels the timer, so only a real pause settles.
            if (ink_settle_ns > 0) {
                if (committed_floor && deferred_present.release_if_committed(
                                           *committed_floor, explicit_commits)) {
                    deferred_present.pause();
                    deferred_present.release_after(ink_settle_ns);
                    metrics.record_ink_release(true);
                    return;
                }
            } else if (committed_floor && deferred_present.release_if_committed(
                                              *committed_floor, explicit_commits)) {
                metrics.record_ink_release(true);
                return;
            }
            if (fallback_wait) {
                if (kind == rm::android::InkEventKind::stroke_end && *fallback_wait > 0 &&
                    !deferred_present.has_pending()) {
                    std::lock_guard present_lock(present_mutex);
                    std::vector<rm::android::Rect> cleanup;
                    {
                        std::lock_guard ink_lock(ink_overlay_mutex);
                        cleanup = ink_overlay.pending_damage();
                    }
                    if (differ.is_initialized() && last_pixel_format && !cleanup.empty()) {
                        deferred_present.ensure_fallback(
                            differ.last_frame(), cleanup, received.load() + 1U,
                            steady_now_ns(), rm::android::hint_ink,
                            *last_pixel_format, *fallback_wait, present_epoch);
                    }
                }
                if (ink_settle_ns > 0) {
                    // Same idle requirement for the fallback path: the pen
                    // stopping is what may settle the stroke, never the app
                    // merely running out of frames mid-sentence.
                    deferred_present.pause();
                    deferred_present.release_after(
                        std::max<std::uint64_t>(*fallback_wait, ink_settle_ns));
                } else {
                    deferred_present.release_after(*fallback_wait);
                }
                if (kind == rm::android::InkEventKind::stroke_end)
                    metrics.record_ink_release(false);
                return;
            }
        }
    };
    // Snapshot only the bounded canonical pixels needed to show or erase the
    // touch ring. The copy happens under present_mutex; the synchronous panel
    // call deliberately happens after it is released so a mono-fast waveform
    // can never hold SurfaceFlinger's frame acknowledgement behind it.
    const auto submit_finger_feedback = [&](rm::android::Point center,
                                             bool visible,
                                             std::vector<std::byte>& scratch) {
        const auto damage = rm::android::finger_feedback_damage(center);
        if (damage.empty()) return false;
        rm::android::PixelFormat format;
        rm::android::ColorAdjustment adjustment;
        bool monochrome_output = false;
        {
            std::lock_guard lock(present_mutex);
            if (!differ.is_initialized() || !last_pixel_format) return false;
            const auto canonical = differ.last_frame();
            const auto row_bytes = static_cast<std::size_t>(damage.width) *
                                   rm::android::kBytesPerPixel;
            scratch.resize(row_bytes * static_cast<std::size_t>(damage.height));
            for (std::int32_t row = 0; row < damage.height; ++row) {
                const auto source =
                    static_cast<std::size_t>(damage.y + row) *
                        rm::android::kDisplayStride +
                    static_cast<std::size_t>(damage.x) *
                        rm::android::kBytesPerPixel;
                std::memcpy(scratch.data() + static_cast<std::size_t>(row) * row_bytes,
                            canonical.data() + source, row_bytes);
            }
            format = *last_pixel_format;
            adjustment = color_adjustment;
            monochrome_output = rm::android::is_monochrome_override(
                policy.override_mode());
        }
        std::string feedback_error;
        if (!backend->finger_feedback(scratch, damage, format,
                                      center.x, center.y, visible,
                                      feedback_error, adjustment,
                                      monochrome_output)) {
            std::cerr << "finger feedback " << (visible ? "show" : "hide")
                      << ": " << feedback_error << '\n';
            return false;
        }
        return true;
    };

    // Touch reader: observes /dev/remarkable-touch (opened read-only, so it
    // never disturbs Android's own reader) to show optional immediate finger
    // feedback, drive the tap-hold-slide quick mode, record the
    // last-action time for the post-action delay, and provide
    // latest-frame motion with genuine drag evidence.
    // Absent or unreadable touch input leaves interaction motion disabled;
    // ordinary damage-guided presentation remains fully functional.
    std::thread touch_thread([&] {
        const int touch_fd = ::open(options.touch_device.c_str(),
                                    O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (touch_fd < 0) {
            std::cerr << "touch device unavailable; gesture/delay features off\n";
            return;
        }
        std::optional<rm::android::InputTransform> touch_transform;
        input_absinfo touch_x_range{};
        input_absinfo touch_y_range{};
        if (::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &touch_x_range) == 0 &&
            ::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &touch_y_range) == 0 &&
            touch_x_range.maximum > touch_x_range.minimum &&
            touch_y_range.maximum > touch_y_range.minimum) {
            touch_transform.emplace(
                rm::android::AxisRange{touch_x_range.minimum,
                                       touch_x_range.maximum},
                rm::android::AxisRange{touch_y_range.minimum,
                                       touch_y_range.maximum},
                static_cast<std::int32_t>(rm::android::kDisplayWidth),
                static_cast<std::int32_t>(rm::android::kDisplayHeight));
        } else {
            // FIFOs used by the host smoke test have no EVIOCGABS metadata.
            // Treat their coordinates as display pixels; a real evdev node is
            // required to publish valid ranges and therefore never uses this.
            touch_transform.emplace(
                rm::android::AxisRange{
                    0, static_cast<std::int32_t>(rm::android::kDisplayWidth) - 1},
                rm::android::AxisRange{
                    0, static_cast<std::int32_t>(rm::android::kDisplayHeight) - 1},
                static_cast<std::int32_t>(rm::android::kDisplayWidth),
                static_cast<std::int32_t>(rm::android::kDisplayHeight));
        }
        using T = rm::android::TouchGestureDetector::Transition;
        rm::android::TouchGestureDetector detector;
        // Type-B multitouch state: only the primary slot (0) drives the gesture.
        std::int32_t slot = 0, x = 0, y = 0;
        std::int32_t touch_start_x = 0, touch_start_y = 0;
        std::uint64_t touch_start_change_ns = 0;
        bool have_pos = false, down = false;
        bool motion_drag = false;
        bool panel_interaction = false;
        bool armed = false; // we turned the quick mode on for this gesture
        bool feedback_visible = false;
        rm::android::Point feedback_center{};
        std::vector<std::byte> feedback_scratch;
        const auto clear_feedback = [&] {
            if (!feedback_visible) return;
            static_cast<void>(submit_finger_feedback(
                feedback_center, false, feedback_scratch));
            feedback_visible = false;
        };
        while (running) {
            pollfd descriptor{touch_fd, POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, 200);
            if (ready <= 0) { if (ready < 0 && errno != EINTR) break; continue; }
            bool gesture_on;
            bool finger_feedback_on;
            {
                std::lock_guard lock(tuning_mutex);
                detector.set_config(tuning.gesture_config());
                gesture_on = tuning.gesture_enabled;
                finger_feedback_on = tuning.finger_feedback_enabled;
            }
            input_event event{};
            while (::read(touch_fd, &event, sizeof(event)) == static_cast<ssize_t>(sizeof(event))) {
                const auto now = steady_now_ns();
                if (event.type == EV_ABS && event.code == ABS_MT_SLOT) { slot = event.value; continue; }
                // Only the primary finger (slot 0) drives the gesture; SYN_REPORT
                // below is global and must run regardless of the current slot.
                if (slot == 0 && event.type == EV_ABS && event.code == ABS_MT_POSITION_X) {
                    x = event.value; have_pos = true;
                }
                else if (slot == 0 && event.type == EV_ABS && event.code == ABS_MT_POSITION_Y) {
                    y = event.value; have_pos = true;
                }
                else if (slot == 0 && event.type == EV_ABS && event.code == ABS_MT_TRACKING_ID &&
                         event.value < 0) {
                    // Finger lifted. Undo only what we actually did: the
                    // detector advances its own state whether or not the
                    // feature is on, so keying the side effects off its
                    // transition alone would force a full refresh at the end of
                    // every drag even with the gesture disabled. `armed` tracks
                    // whether *we* turned the quick mode on, which also means a
                    // gesture in flight is still cleaned up if the feature is
                    // switched off midway.
                    static_cast<void>(detector.on_up(now));
                    if (!motion_drag) {
                        activity_tap_generation.fetch_add(1,
                            std::memory_order_release);
                        bool threshold_reached = false;
                        std::uint32_t threshold = 0;
                        {
                            std::lock_guard tap_lock(tap_refresh_mutex);
                            threshold = tap_refresh_counter.threshold();
                            threshold_reached = tap_refresh_counter.completed_tap();
                        }
                        if (threshold_reached) {
                            tap_refresh_baseline_change_ns.store(
                                touch_start_change_ns, std::memory_order_relaxed);
                            tap_refresh_requested_at_ns.store(
                                now, std::memory_order_relaxed);
                            const auto generation =
                                tap_refresh_request_generation.fetch_add(
                                    1, std::memory_order_release) + 1U;
                            std::cerr << "tap-count refresh armed: generation="
                                      << generation << " threshold=" << threshold
                                      << '\n';
                        }
                    }
                    if (armed && !latest_motion_enabled) {
                        transient_override.store(
                            static_cast<int>(rm::android::PolicyOverride::automatic));
                        refresh_requested = true; // clean re-render in the restored mode
                        armed = false;
                        std::cerr << "gesture: quick mode off\n";
                    }
                    // Clear while the interaction gate is still held. A
                    // pending app frame cannot overtake this high-priority
                    // restore and leave the temporary ring on top of its
                    // final pixels.
                    clear_feedback();
                    down = false;
                    if (panel_interaction) {
                        backend->end_interaction(
                            interaction_generation.load(std::memory_order_acquire));
                    }
                    panel_interaction = false;
                    motion_drag = false;
                    // Publish the lift timestamp before waking deferred work.
                    // Its next deadline is therefore exactly touch_hold_ns
                    // after this event, never now + ink_settle_ns.
                    last_touch_ns.store(now, std::memory_order_relaxed);
                    touch_finger_down.store(false, std::memory_order_release);
                    touch_drag_active.store(false, std::memory_order_release);
                    deferred_present.notify_activity_changed();
                    deferred.notify_activity_changed();
                    have_pos = false;
                }
                else if (event.type == EV_SYN && event.code == SYN_REPORT) {
                    // Any touch report counts as a user action for the delay feature.
                    last_touch_ns.store(now);
                    if (!have_pos) continue;
                    if (!down) {
                        down = true;
                        motion_drag = false;
                        touch_finger_down.store(true, std::memory_order_release);
                        touch_drag_active.store(false, std::memory_order_release);
                        // Publish contact to the panel owner immediately. The
                        // generation changes only after drag slop, but even a
                        // tap must cancel a terminal job inside its 50-ms
                        // commit guard before Quill becomes non-preemptible.
                        reader_interaction_generation.fetch_add(
                            1, std::memory_order_acq_rel);
                        backend->begin_interaction(
                            interaction_generation.load(std::memory_order_acquire));
                        panel_interaction = true;
                        deferred_present.notify_activity_changed();
                        deferred.notify_activity_changed();
                        touch_start_x = x;
                        touch_start_y = y;
                        touch_start_change_ns =
                            last_canonical_change_ns.load(std::memory_order_acquire);
                        static_cast<void>(detector.on_down(x, y, now));
                        if (finger_feedback_on) {
                            feedback_center = touch_transform->map(x, y);
                            feedback_visible = submit_finger_feedback(
                                feedback_center, true, feedback_scratch);
                        }
                    }
                    else {
                        if (!finger_feedback_on) clear_feedback();
                        const auto dx = static_cast<std::int64_t>(x) - touch_start_x;
                        const auto dy = static_cast<std::int64_t>(y) - touch_start_y;
                        if (!motion_drag &&
                            dx * dx + dy * dy >= motion_touch_slop * motion_touch_slop) {
                            motion_drag = true;
                            activity_drag_started_ns.store(now,
                                                           std::memory_order_release);
                            touch_drag_active.store(true, std::memory_order_release);
                            touch_drag_started_ns.store(now, std::memory_order_release);
                            // This is deliberately emitted from the input
                            // thread, before Android's next frame. It cancels
                            // pending panel work at the actual interaction
                            // boundary instead of waiting behind a quality
                            // job merely to reach frame admission.
                            const auto generation = interaction_generation.fetch_add(
                                1, std::memory_order_acq_rel) + 1U;
                            backend->begin_interaction(generation);
                            panel_interaction = true;
                            // The contact has become a scroll rather than a
                            // tap; remove its confirmation before motion frames
                            // begin instead of dragging a stale ring with it.
                            clear_feedback();
                        }
                        if (!latest_motion_enabled && gesture_on &&
                            detector.on_move(x, y, now) == T::activate) {
                            transient_override.store(
                                static_cast<int>(rm::android::PolicyOverride::mono_fast));
                            armed = true;
                            std::cerr << "gesture: quick mode on\n";
                        }
                    }
                }
            }
        }
        clear_feedback();
        if (down && panel_interaction) {
            backend->end_interaction(
                interaction_generation.load(std::memory_order_acquire));
        }
        touch_finger_down.store(false, std::memory_order_release);
        touch_drag_active.store(false, std::memory_order_release);
        last_touch_ns.store(steady_now_ns(), std::memory_order_relaxed);
        deferred_present.notify_activity_changed();
        deferred.notify_activity_changed();
        ::close(touch_fd);
    });

    // Standby artwork. An e-ink panel keeps displaying whatever was written to
    // it last. On request the panel is overwritten with a chosen image, or the
    // transparent marker is blended over the backend's last submitted pixels.
    // The tile differ is reset, which makes the first frame after wake repaint
    // in full and so clears the artwork again.
    //
    // Watch the containing directory so atomic replacements and new request
    // files are both observed without waking the CPU five times per second.
    // A slow fallback poll remains for kernels without inotify.
    // Services an explicit refresh request the moment it arrives, rather than
    // waiting for the guest to send another frame: the panel already holds the
    // image, so re-presenting the differ's copy of it with a full-refresh
    // waveform is enough to clear accumulated ghosting.
    // systemd readiness includes the initial per-app display policy. Without
    // this boundary Android can submit its first frame while the worker still
    // has the automatic default selected, then receive a redundant whole-panel
    // repaint when the on-disk mode is applied a few milliseconds later.
    std::atomic_bool initial_policy_loaded{false};
    std::thread refresh_thread([&] {
        // Debounce for a mode change: long enough that an app switch's own
        // first frame arrives and applies the mode for free, short enough to
        // feel immediate when the screen really is idle.
        constexpr std::uint64_t kModeSettleNs = 400'000'000ULL;
        // Slider previews are intentionally much quicker than waveform-mode
        // changes. Android already debounces writes; this last quiet window
        // coalesces a burst of SeekBar events into the newest whole-frame job.
        constexpr std::uint64_t kColorSettleNs = 80'000'000ULL;
        // A floor between mode repaints, so a burst of foreground changes can
        // never turn into a burst of full-panel work.
        constexpr std::uint64_t kModeRepaintFloorNs = 3'000'000'000ULL;
        // WindowManager can submit a second, overlay-sized frame after the
        // first post-layout callback. Wait through that observed tail so the
        // clean lands once on the final pixels, rather than cleaning an
        // intermediate sheet and then letting a colour update ghost over it.
        constexpr std::uint64_t kRegionRefreshQuietNs = 400'000'000ULL;
        // A threshold tap may produce its first changed frame asynchronously,
        // but it must not leave a latent request that a clock tick minutes
        // later can claim. Once one real response qualifies inside this
        // window, subsequent loading frames may continue for any duration and
        // keep moving the normal quiet endpoint.
        constexpr std::uint64_t kTapResponseWindowNs = 5'000'000'000ULL;
        const rm::android::Rect whole_panel{
            0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
            static_cast<std::int32_t>(rm::android::kDisplayHeight)};
        const auto default_settled_request = [&] {
            return rm::android::SettledRefreshRequest{
                0, rm::android::SettledRefreshKind::full_panel, whole_panel};
        };
        const auto read_settled_request = [&]()
                -> std::optional<rm::android::SettledRefreshRequest> {
            std::ifstream input(options.settled_refresh_request);
            if (!input) return std::nullopt;
            const std::string text((std::istreambuf_iterator<char>(input)),
                                   std::istreambuf_iterator<char>());
            return rm::android::parse_settled_refresh_request(text);
        };
        std::uint64_t last_mode_repaint_ns = 0;
        std::uint64_t settled_seen_generation =
            settled_refresh_generation.load(std::memory_order_acquire);
        std::uint64_t settled_handled_generation = settled_seen_generation;
        std::uint64_t last_external_refresh_request_id = 0;
        if (const auto existing = read_settled_request())
            last_external_refresh_request_id = existing->request_id;
        auto settled_request = default_settled_request();
        auto settled_queued_request = default_settled_request();
        std::uint64_t settled_requested_at_ns = 0;
        std::uint64_t settled_queued_generation = 0;
        std::uint64_t settled_queued_activity_ns = 0;
        std::uint64_t settled_queued_sequence = 0;
        std::uint64_t last_foreground_activity_generation = 0;
        std::uint64_t last_foreground_component_generation = 0;
        std::uint64_t last_foreground_transition_generation = 0;
        std::uint64_t activity_tap_seen_generation =
            activity_tap_generation.load(std::memory_order_acquire);
        std::uint64_t activity_drag_seen_ns =
            activity_drag_started_ns.load(std::memory_order_acquire);
        std::uint64_t tap_refresh_seen_generation =
            tap_refresh_request_generation.load(std::memory_order_acquire);
        std::uint64_t tap_refresh_handled_generation =
            tap_refresh_seen_generation;
        std::uint64_t tap_refresh_requested_ns = 0;
        std::uint64_t tap_refresh_baseline_ns = 0;
        bool tap_refresh_waiting_for_exact = false;
        bool tap_refresh_content_qualified = false;
        bool automatic_refresh_waiting_for_exact = false;
        const auto settled_full_activity_ns = [&] {
            // Complete requests follow substantive application-band RGB, not
            // a repeated transaction or a status-bar clock tick which happens
            // to arrive while the first terminal clean is executing.
            return last_settled_content_change_ns.load(
                std::memory_order_acquire);
        };
        const auto settled_request_tracks_region = [](const auto& request) {
            return request.kind ==
                       rm::android::SettledRefreshKind::full_panel_region_endpoint ||
                   request.kind ==
                       rm::android::SettledRefreshKind::mono_quality_region;
        };
        const auto settled_request_requires_activity = [](const auto& request) {
            return request.kind ==
                rm::android::SettledRefreshKind::full_panel_region_endpoint;
        };
        const auto settled_request_activity_ns = [&](const auto& request) {
            return settled_request_tracks_region(request)
                ? settled_region_activity_ns.load(std::memory_order_acquire)
                : settled_full_activity_ns();
        };
        while (running) {
            const auto current_tap_refresh_generation =
                tap_refresh_request_generation.load(std::memory_order_acquire);
            if (current_tap_refresh_generation != tap_refresh_seen_generation) {
                tap_refresh_seen_generation = current_tap_refresh_generation;
                tap_refresh_requested_ns =
                    tap_refresh_requested_at_ns.load(std::memory_order_relaxed);
                tap_refresh_baseline_ns =
                    tap_refresh_baseline_change_ns.load(std::memory_order_relaxed);
                tap_refresh_waiting_for_exact = false;
                tap_refresh_content_qualified = false;
            }
            const auto current_settled_generation =
                settled_refresh_generation.load(std::memory_order_acquire);
            if (current_settled_generation != settled_seen_generation) {
                settled_seen_generation = current_settled_generation;
                settled_requested_at_ns = steady_now_ns();
                settled_request = default_settled_request();
                if (const auto requested = read_settled_request();
                    requested &&
                    requested->request_id != last_external_refresh_request_id) {
                    settled_request = *requested;
                    last_external_refresh_request_id = requested->request_id;
                }
                if (settled_request_tracks_region(settled_request)) {
                    settled_region_generation.store(0, std::memory_order_release);
                    settled_region_x.store(settled_request.region.x,
                                           std::memory_order_relaxed);
                    settled_region_y.store(settled_request.region.y,
                                           std::memory_order_relaxed);
                    settled_region_width.store(settled_request.region.width,
                                               std::memory_order_relaxed);
                    settled_region_height.store(settled_request.region.height,
                                                std::memory_order_relaxed);
                    // Full-region picker requests are published before the
                    // overlay mutation. Zero means the requested pixels have
                    // not crossed FrameServer yet; do not flash the old
                    // canonical screen merely because 400 ms elapsed. The
                    // older bounded mono-region contract remains usable for
                    // callers which publish after their final layout frame.
                    settled_region_activity_ns.store(
                        settled_request_requires_activity(settled_request)
                            ? 0 : settled_requested_at_ns,
                        std::memory_order_release);
                    settled_region_generation.store(settled_seen_generation,
                                                    std::memory_order_release);
                } else {
                    settled_region_generation.store(0, std::memory_order_release);
                }
                // A newer endpoint supersedes an older queued endpoint. Its
                // panel job may already be non-preemptible, but it must not be
                // mistaken for fulfillment of the newer request.
                if (settled_queued_generation != settled_seen_generation) {
                    settled_queued_sequence = 0;
                    watched_settled_sequence.store(0, std::memory_order_release);
                    completed_settled_sequence.store(0, std::memory_order_release);
                }
            }
            {
                std::lock_guard lock(present_mutex);
                drain_panel_completions();
                bool settled_sequence_completed =
                    settled_queued_sequence != 0 &&
                    completed_settled_sequence.load(std::memory_order_acquire) ==
                        settled_queued_sequence;
                if (settled_queued_sequence != 0 &&
                    !settled_sequence_completed &&
                    settled_queued_request.kind ==
                        rm::android::SettledRefreshKind::mono_quality_region) {
                    // Latest-frame replacement preserves a pending terminal
                    // waveform but gives the replacement its own sequence.
                    // Follow that explicit terminal slot instead of comparing
                    // numeric sequences: guest and host sequence domains are
                    // intentionally independent and cannot be ordered.
                    const auto panel = backend->panel_queue();
                    std::uint64_t replacement_sequence = 0;
                    if (panel.pending_terminal && panel.pending_sequence != 0 &&
                        panel.pending_sequence != settled_queued_sequence) {
                        replacement_sequence = panel.pending_sequence;
                    } else if (panel.executing_terminal &&
                               panel.executing_sequence != 0 &&
                               panel.executing_sequence != settled_queued_sequence) {
                        replacement_sequence = panel.executing_sequence;
                    }
                    if (replacement_sequence != 0) {
                        settled_queued_sequence = replacement_sequence;
                        settled_queued_activity_ns =
                            settled_region_activity_ns.load(std::memory_order_acquire);
                        completed_settled_sequence.store(0,
                                                         std::memory_order_release);
                        watched_settled_sequence.store(replacement_sequence,
                                                       std::memory_order_release);
                        std::cerr << "settled region refresh followed terminal replacement: "
                                  << "generation=" << settled_queued_generation
                                  << " sequence=" << replacement_sequence << '\n';
                    }
                    settled_sequence_completed =
                        completed_settled_sequence.load(std::memory_order_acquire) ==
                        settled_queued_sequence;
                }
                if (settled_sequence_completed) {
                    const auto activity =
                        settled_request_activity_ns(settled_queued_request);
                    if (settled_queued_generation == settled_seen_generation &&
                        activity == settled_queued_activity_ns) {
                        settled_handled_generation = settled_queued_generation;
                        if (settled_queued_request.kind ==
                            rm::android::SettledRefreshKind::mono_quality_region) {
                            const auto& region = settled_queued_request.region;
                            std::cerr << "settled region refresh complete: generation="
                                      << settled_handled_generation
                                      << " region=" << region.x << ',' << region.y
                                      << ' ' << region.width << 'x' << region.height << '\n';
                        } else if (settled_queued_request.kind ==
                                   rm::android::SettledRefreshKind::
                                       full_panel_region_endpoint) {
                            const auto& region = settled_queued_request.region;
                            std::cerr << "settled full-region refresh complete: generation="
                                      << settled_handled_generation
                                      << " region=" << region.x << ',' << region.y
                                      << ' ' << region.width << 'x' << region.height << '\n';
                        } else {
                            std::cerr << "settled refresh complete: generation="
                                      << settled_handled_generation << '\n';
                        }
                    } else if (settled_request_tracks_region(
                                   settled_queued_request) &&
                               activity != settled_queued_activity_ns) {
                        std::cerr << "settled scoped refresh superseded by intersecting frame: "
                                  << "generation=" << settled_queued_generation << '\n';
                    }
                    settled_queued_sequence = 0;
                    watched_settled_sequence.store(0, std::memory_order_release);
                    completed_settled_sequence.store(0, std::memory_order_release);
                }
                // Home and SystemUI can request a settled full endpoint just
                // before an incoming clean-mode app earns its own activity or
                // pigment-debt clean. Once that newer whole-panel job really
                // completes, replaying the older request is a duplicate flash.
                //
                // Run this after consuming a watched settled completion. The
                // owner can return that completion and a newer activity clean
                // in the same mailbox drain. In that ordering the watched
                // sequence must first be cleared before the newer completion
                // is allowed to subsume it; checking above the completion
                // block caused the settled endpoint to be queued a third time.
                // It remains safe only when the completed job was enqueued
                // after both the request and the newest relevant frame. A
                // full-region endpoint can therefore use Color #6's own
                // whole-panel completion; a bounded mono-quality request
                // cannot because its actuator has different semantics.
                if (settled_queued_sequence == 0 &&
                    settled_seen_generation != settled_handled_generation &&
                    rm::android::completed_full_refresh_subsumes_settled_request(
                        settled_request.kind,
                        settled_requested_at_ns,
                        settled_request_activity_ns(settled_request),
                        last_completed_color_full_enqueued_ns)) {
                    settled_handled_generation = settled_seen_generation;
                    std::cerr << "settled full refresh subsumed by completed clean: "
                              << "generation=" << settled_handled_generation
                              << " sequence="
                              << last_completed_color_full_sequence << '\n';
                }
            }
            // The per-app override and the dynamic tuning are re-read here
            // rather than while handling a frame: a mode chosen with the
            // screen standing still produces no frame, so a reload that only
            // ran on the presentation path was never reached - which is
            // exactly when an instant switch matters most. The files are read
            // before the lock is taken; only applying the result needs it.
            if (mode_reload_requested.exchange(false)) {
                rm::android::ForegroundPolicySignal foreground_signal;
                bool foreground_signal_valid = false;
                {
                    std::ifstream mode_input(options.mode_file);
                    if (mode_input) {
                        const std::string mode_text(
                            (std::istreambuf_iterator<char>(mode_input)),
                            std::istreambuf_iterator<char>());
                        foreground_signal_valid =
                            rm::android::parse_foreground_policy_signal(
                                mode_text, foreground_signal);
                    }
                }
                const auto override_mode = foreground_signal_valid
                    ? foreground_signal.mode
                    : rm::android::PolicyOverride::automatic;
                std::optional<rm::android::DisplayTuning> parsed;
                {
                    std::ifstream tuning_input(options.tuning_file);
                    if (tuning_input) {
                        std::string tuning_text((std::istreambuf_iterator<char>(tuning_input)),
                                                std::istreambuf_iterator<char>());
                        parsed = rm::android::parse_display_tuning(tuning_text);
                    }
                }
                rm::android::ColorAdjustment parsed_color;
                {
                    std::ifstream color_input(options.color_file);
                    if (color_input) {
                        const std::string color_text(
                            (std::istreambuf_iterator<char>(color_input)),
                            std::istreambuf_iterator<char>());
                        parsed_color = rm::android::parse_color_adjustment(color_text);
                    }
                }
                {
                    std::lock_guard lock(present_mutex);
                    drain_panel_completions();
                    const auto changed_at = steady_now_ns();
                    const auto previous_override = policy.override_mode();
                    const bool mode_changed =
                        override_mode != previous_override;
                    const bool foreground_edge = foreground_signal_valid &&
                        foreground_signal.activity_generation != 0 &&
                        foreground_signal.activity_generation !=
                            last_foreground_activity_generation;
                    if (foreground_edge) {
                        last_foreground_activity_generation =
                            foreground_signal.activity_generation;
                        // A tap budget belongs to one foreground-app session.
                        // Reset even when the next app happens to use the same
                        // numeric threshold, because display tuning alone does
                        // not carry package identity to the host.
                        {
                            std::lock_guard tap_lock(tap_refresh_mutex);
                            tap_refresh_counter.reset();
                            tap_refresh_cancel_generation.store(
                                tap_refresh_request_generation.load(
                                    std::memory_order_acquire),
                                std::memory_order_release);
                        }
                    }
                    const bool component_edge = foreground_signal_valid &&
                        foreground_signal.component_generation != 0 &&
                        foreground_signal.component_generation !=
                            last_foreground_component_generation;
                    if (component_edge) {
                        last_foreground_component_generation =
                            foreground_signal.component_generation;
                    }
                    const bool transition_edge = foreground_signal_valid &&
                        foreground_signal.transition_generation != 0 &&
                        foreground_signal.transition_generation !=
                            last_foreground_transition_generation;
                    const auto foreground_edge_ns = foreground_edge
                        ? rm::android::foreground_signal_edge_ns(
                              foreground_signal.activity_generation, changed_at)
                        : changed_at;
                    const auto component_edge_ns = component_edge
                        ? rm::android::foreground_signal_edge_ns(
                              foreground_signal.component_generation, changed_at)
                        : changed_at;
                    const auto transition_edge_ns = transition_edge
                        ? rm::android::foreground_signal_edge_ns(
                              foreground_signal.transition_generation, changed_at)
                        : changed_at;
                    if (transition_edge) {
                        last_foreground_transition_generation =
                            foreground_signal.transition_generation;
                    }
                    // Legacy first-line-only writers cannot preserve same-mode
                    // app edges, but a transition into colour-full is still a
                    // useful activity boundary. New androidd versions always
                    // provide the anonymous generation above.
                    const bool legacy_activity_edge = mode_changed &&
                        rm::android::is_activity_clean_override(override_mode) &&
                        !foreground_signal.has_activity_generation;
                    const bool activity_edge = foreground_edge || legacy_activity_edge;
                    const bool activity_owned = activity_edge &&
                        rm::android::is_activity_refresh_override(override_mode);
                    const bool component_owned = component_edge &&
                        rm::android::is_activity_refresh_override(override_mode);
                    const auto configured_reader_pages =
                        foreground_signal_valid && foreground_signal.has_reader_pages
                            ? foreground_signal.reader_pages : 0U;
                    const bool cleanup_actuator_changed = mode_changed &&
                        rm::android::is_activity_refresh_override(previous_override) &&
                        rm::android::is_activity_refresh_override(override_mode) &&
                        rm::android::automatic_cleanup_method(
                            previous_override,
                            rm::android::FullRefreshCause::activity_debt) !=
                        rm::android::automatic_cleanup_method(
                            override_mode,
                            rm::android::FullRefreshCause::activity_debt);

                    if (cleanup_actuator_changed) {
                        auto activity_canceled = backend->cancel_pending_refresh(
                            rm::android::FullRefreshCause::activity_debt);
                        auto reader_canceled = backend->cancel_pending_refresh(
                            rm::android::FullRefreshCause::reader_debt);
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     activity_canceled.begin(),
                                                     activity_canceled.end());
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     reader_canceled.begin(),
                                                     reader_canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        static_cast<void>(activity_refresh.revoke_pending_cleanup());
                        static_cast<void>(reader_refresh.revoke_pending_cleanup());
                        clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                        clear_exact_cleanup_owner(ExactCleanupOwner::reader);
                        std::cerr << "cleanup actuator changed: "
                                  << rm::android::policy_override_name(
                                         previous_override)
                                  << " -> "
                                  << rm::android::policy_override_name(override_mode)
                                  << " canceled_pixels="
                                  << rm::android::damage_area(activity_canceled) +
                                         rm::android::damage_area(reader_canceled)
                                  << '\n';
                    }

                    const bool reader_profile_edge = foreground_edge || component_edge ||
                        transition_edge ||
                        configured_reader_pages != reader_refresh.refresh_pages();
                    if (reader_profile_edge) {
                        auto canceled = backend->cancel_pending_refresh(
                            rm::android::FullRefreshCause::reader_debt);
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        clear_exact_cleanup_owner(ExactCleanupOwner::reader);
                        const auto generation = foreground_edge
                            ? foreground_signal.activity_generation
                            : component_edge
                                ? foreground_signal.component_generation
                                : transition_edge
                                    ? foreground_signal.transition_generation
                                : changed_at;
                        reader_refresh.begin(
                            configured_reader_pages, generation, changed_at);
                        std::cerr << "reader cleanup "
                                  << (configured_reader_pages == 0 ? "disabled" : "armed")
                                  << ": generation=" << generation
                                  << " pages=" << configured_reader_pages
                                  << " minimum_content_pixels="
                                  << reader_refresh.minimum_content_pixels() << '\n';
                    }

                    if (transition_edge) {
                        if (rm::android::is_complete_scan_override(override_mode) &&
                            full_gpu_transition_deposit.begin(
                                foreground_signal.transition_generation,
                                transition_edge_ns,
                                full_gpu_transition_deposit_ns)) {
                            // A complete scene can win present_mutex just
                            // before this file edge is consumed. Ordinary #6
                            // full jobs carry a short owner guard, making that
                            // race replaceable; explicit/terminal causes are
                            // intentionally immune to this cancellation.
                            auto canceled = backend->cancel_pending_refresh(
                                rm::android::FullRefreshCause::none);
                            canceled_panel_damage.insert(
                                canceled_panel_damage.end(), canceled.begin(),
                                canceled.end());
                            canceled_panel_damage = rm::android::normalize_damage(
                                canceled_panel_damage);
                            const auto now_ns = steady_now_ns();
                            std::cerr << "color #6 transition deposit armed: generation="
                                      << foreground_signal.transition_generation
                                      << " remaining_ms="
                                      << (full_gpu_transition_deposit.deadline_ns() >
                                                  now_ns
                                              ? (full_gpu_transition_deposit.deadline_ns() -
                                                 now_ns) /
                                                    1'000'000ULL
                                              : 0)
                                      << " canceled_unclassified_pixels="
                                      << rm::android::damage_area(canceled) << '\n';
                        } else if (!rm::android::is_complete_scan_override(
                                       override_mode)) {
                            full_gpu_transition_deposit.clear();
                        }
                    }

                    if (transition_edge && activity_refresh.active()) {
                        auto canceled = backend->cancel_pending_refresh(
                            rm::android::FullRefreshCause::activity_debt);
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        if (activity_refresh.suspend_for_transition(
                                transition_edge_ns)) {
                            clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                            std::cerr << "foreground task transition suspended activity: "
                                      << "generation="
                                      << foreground_signal.transition_generation
                                      << " prior_activity_generation="
                                      << activity_refresh.generation()
                                      << " canceled_pixels="
                                      << rm::android::damage_area(canceled) << '\n';
                        }
                    }

                    if (activity_owned) {
                        auto canceled = backend->cancel_pending_refresh(
                            rm::android::FullRefreshCause::activity_debt);
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        const auto generation = foreground_edge
                            ? foreground_signal.activity_generation : changed_at;
                        begin_activity_refresh(
                            override_mode, generation, foreground_edge_ns,
                            foreground_signal.cold_start);
                        activity_tap_seen_generation =
                            activity_tap_generation.load(
                                std::memory_order_acquire);
                        clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                        // Do not flash a splash or skeleton merely to apply
                        // a mode. Completed content must first earn a clean.
                        mode_changed_at_ns.store(0);
                        std::cerr << "foreground activity armed: generation="
                                  << generation << " debt_pixels="
                                  << activity_refresh.required_pixels()
                                  << " cold_start="
                                  << (activity_refresh.cold_start() ? 1 : 0)
                                  << " reported_cold_start="
                                  << (foreground_signal.cold_start ? 1 : 0)
                                  << " cold_substantive_presents="
                                  << cold_activity_substantive_presents
                                  << " repeat_debt_pixels="
                                  << (override_mode ==
                                              rm::android::PolicyOverride::color
                                          ? flicker_activity_repeat_pixels
                                          : activity_refresh_repeat_debt_pixels)
                                  << '\n';
                    } else if (component_owned) {
                        full_gpu_transition_deposit.clear();
                        // A component edge resolves the anonymous transition,
                        // but retains the existing component-continuation
                        // rules below. Only a new foreground launch may import
                        // the early transition evidence.
                        const auto tap_generation =
                            activity_tap_generation.load(std::memory_order_acquire);
                        const bool follows_tap =
                            tap_generation != activity_tap_seen_generation;
                        activity_tap_seen_generation = tap_generation;
                        const auto generation =
                            foreground_signal.component_generation;
                        if (!activity_refresh.active()) {
                            begin_activity_refresh(override_mode, generation,
                                                   component_edge_ns, false);
                            clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                            mode_changed_at_ns.store(0);
                            std::cerr << "foreground component armed warm activity: "
                                         "generation="
                                      << generation << '\n';
                        } else if (activity_refresh.waiting_for_interaction()) {
                            if (follows_tap && activity_refresh.rearm_after_interaction(
                                    component_edge_ns, generation)) {
                                clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                                mode_changed_at_ns.store(0);
                                std::cerr << "foreground component rearmed after tap: "
                                             "generation="
                                          << generation << '\n';
                            } else {
                                std::cerr << "foreground component coalesced after clean: "
                                             "generation="
                                          << generation << " follows_tap="
                                          << (follows_tap ? 1 : 0) << '\n';
                            }
                        } else {
                            auto canceled = backend->cancel_pending_refresh(
                                rm::android::FullRefreshCause::activity_debt);
                            canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                         canceled.begin(), canceled.end());
                            canceled_panel_damage =
                                rm::android::normalize_damage(canceled_panel_damage);
                            if (activity_refresh.continue_after_transition(
                                    generation, component_edge_ns)) {
                                clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                                mode_changed_at_ns.store(0);
                                std::cerr << "foreground component continued activity: "
                                             "generation="
                                          << generation << " cold_start="
                                          << (activity_refresh.cold_start() ? 1 : 0)
                                          << " follows_tap="
                                          << (follows_tap ? 1 : 0)
                                          << " canceled_pixels="
                                          << rm::android::damage_area(canceled) << '\n';
                            }
                        }
                    } else if (!rm::android::is_activity_refresh_override(
                                   override_mode)) {
                        activity_refresh.cancel();
                        full_gpu_transition_deposit.clear();
                        clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                    }

                    if (mode_changed) {
                        deferred.cancel();
                        admission_animation_detector.reset();
                        animation_exact_probe_pending = false;
                        policy.set_override(override_mode);
                        const bool monochrome_output =
                            rm::android::is_monochrome_override(override_mode);
                        selected_monochrome_output.store(
                            monochrome_output, std::memory_order_release);
                        backend->set_monochrome_output(monochrome_output);
                        // A physical waveform-class change affects the *whole*
                        // screen, but mono is flattened only while copying the
                        // canonical RGB scene into Quill. The canonical itself
                        // therefore stays valid across ordinary mono/colour
                        // edges; the repaint obligation below changes what is
                        // on glass. Color #6 alone retains its complete-scan
                        // first-frame reset.
                        const bool repaint_required =
                            rm::android::override_transition_requires_repaint(
                                previous_override, override_mode);
                        if (rm::android::override_transition_requires_reset(
                                previous_override, override_mode)) {
                            differ.reset();
                        }
                        if (!activity_owned && !component_owned && repaint_required) {
                            // There is nothing to repaint before the first
                            // canonical frame. Keeping an obligation here made
                            // the first correctly-modeled frame race a second,
                            // redundant full-panel mode repaint at startup.
                            if (differ.is_initialized() && last_pixel_format) {
                                mode_changed_at_ns.store(changed_at);
                            } else {
                                mode_changed_at_ns.store(0);
                            }
                        } else if (!repaint_required) {
                            mode_changed_at_ns.store(0);
                        }
                    }
                    if (parsed_color != color_adjustment) {
                        color_adjustment = parsed_color;
                        color_changed_at_ns.store(steady_now_ns());
                    }
                    if (parsed) {
                        policy.set_dynamic_config(parsed->dynamic_config());
                        motion_flash_debt_percent =
                            parsed->motion_flash_debt_percent;
                        motion_flash_debt_threshold_pixels =
                            kPanelPixels * motion_flash_debt_percent / 100U;
                        metrics.set_motion_ghost_debt_threshold(
                            motion_flash_debt_threshold_pixels);
                    }
                    metrics.set_reader_refresh(
                        reader_refresh.enabled(), reader_refresh.refresh_pages(),
                        reader_refresh.pages_since_clean(),
                        reader_refresh.candidate_presents(),
                        reader_refresh.pending());
                }
                if (parsed) {
                    bool tap_threshold_changed = false;
                    {
                        std::lock_guard tap_lock(tap_refresh_mutex);
                        tap_threshold_changed = tap_refresh_counter.threshold() !=
                            parsed->refresh_after_taps;
                        tap_refresh_counter.set_threshold(
                            parsed->refresh_after_taps);
                        if (tap_threshold_changed) {
                            tap_refresh_cancel_generation.store(
                                tap_refresh_request_generation.load(
                                    std::memory_order_acquire),
                                std::memory_order_release);
                        }
                    }
                    if (tap_threshold_changed) {
                        std::cerr << "tap-count refresh configured: threshold="
                                  << parsed->refresh_after_taps << '\n';
                    }
                    std::lock_guard tlock(tuning_mutex);
                    tuning = *parsed;
                }
                initial_policy_loaded.store(true, std::memory_order_release);
            }
            // A mode repaint or explicit full refresh already executing cannot
            // be preempted by high-priority ink. Leave requests pending until
            // contact ends instead of injecting a visible pen stall.
            if (ink_stroke_active.load(std::memory_order_relaxed)) {
                std::unique_lock activity_lock(ink_activity_mutex);
                ink_activity_changed.wait(activity_lock, [&] {
                    return !running ||
                           !ink_stroke_active.load(std::memory_order_relaxed);
                });
                continue;
            }
            const auto color_changed_at = color_changed_at_ns.load();
            if (color_changed_at != 0) {
                const auto now = steady_now_ns();
                if (now - color_changed_at >= kColorSettleNs) {
                    std::lock_guard lock(present_mutex);
                    drain_panel_completions();
                    if (last_pixel_format && !differ.last_frame().empty()) {
                        auto expected = color_changed_at;
                        if (color_changed_at_ns.compare_exchange_strong(expected, 0)) {
                            // AUTO must preview through a colour-capable waveform even when
                            // the last completed frame happened to use a transient mono mode
                            // (for example, immediately after scrolling). Otherwise hue,
                            // temperature, tint, and channel controls appear inert until the
                            // next colour frame. Explicit monochrome modes remain monochrome.
                            auto repaint_mode = policy.override_update_mode().value_or(
                                rm::android::UpdateMode::color);
                            const bool pending_clean_mono_transition =
                                mode_changed_at_ns.load() != 0 &&
                                policy.override_mode() ==
                                    rm::android::PolicyOverride::mono_quality;
                            // Live colour tuning must never turn a slider move
                            // into a full-panel inversion flash. Full-colour
                            // mode still uses its normal waveform on future
                            // content updates; this one visual preview uses the
                            // non-flashing colour waveform. The sole exception
                            // is a simultaneous Monochrome-clean transition:
                            // its pending full pigment cleanup must not be
                            // falsely satisfied by this partial preview.
                            if (repaint_mode == rm::android::UpdateMode::color_full &&
                                !pending_clean_mono_transition)
                                repaint_mode = rm::android::UpdateMode::color;
                            const std::vector<rm::android::Rect> whole{
                                {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                                 static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                            std::string repaint_error;
                            bool panel_queued = false;
                            const auto sequence = present_epoch + 1U;
                            const bool accepted = backend->enqueue_latest(
                                differ.last_frame(), whole, *last_pixel_format,
                                repaint_mode, sequence, {},
                                pending_clean_mono_transition, false,
                                interaction_generation.load(std::memory_order_acquire),
                                repaint_error, &panel_queued, color_adjustment,
                                make_panel_context(
                                    false, rm::android::FullRefreshCause::mode_change));
                            if (!accepted || !panel_queued) {
                                if (!accepted)
                                    std::cerr << "color adjustment: " << repaint_error << '\n';
                                std::uint64_t cleared = 0;
                                static_cast<void>(color_changed_at_ns.compare_exchange_strong(
                                    cleared, steady_now_ns()));
                            } else {
                                if (repaint_mode ==
                                    rm::android::UpdateMode::color_full)
                                    policy.mark_full_refresh_pending();
                                present_epoch = sequence;
                                // This complete repaint also applied any
                                // simultaneous waveform selection.
                                mode_changed_at_ns.store(0);
                                std::cerr << "waveform queued: "
                                          << rm::android::update_mode_name(repaint_mode)
                                          << " (color adjustment)\n";
                            }
                        }
                    }
                }
            }
            const auto changed_at = mode_changed_at_ns.load();
            if (changed_at != 0) {
                const auto now = steady_now_ns();
                if (now - changed_at >= kModeSettleNs) {
                    std::lock_guard lock(present_mutex);
                    drain_panel_completions();
                    // A frame completed since the change already carries the
                    // new mode. Queue admission alone is not sufficient here:
                    // that frame may still be replaceable in the mailbox.
                    const auto pinned = policy.override_update_mode();
                    const bool served = pinned && last_completed_mode &&
                        last_completed_enqueued_ns >= changed_at &&
                        rm::android::mode_transition_completion_serves(
                            policy.override_mode(), *last_completed_mode,
                            last_completed_monochrome_output,
                            last_completed_whole_panel);
                    const bool activity_owned =
                        rm::android::is_activity_refresh_override(
                            policy.override_mode()) &&
                        activity_refresh.active();
                    const bool too_soon = last_mode_repaint_ns != 0 &&
                                          now - last_mode_repaint_ns < kModeRepaintFloorNs;
                    if (activity_owned) {
                        // The normal 400-ms mode repaint is precisely the
                        // intermediate app-transition flash this guard avoids.
                        // Actual completed content now has to earn the final
                        // color-full endpoint.
                        auto expected = changed_at;
                        static_cast<void>(mode_changed_at_ns.compare_exchange_strong(
                            expected, 0));
                    } else if (served || !pinned || !last_pixel_format) {
                        auto expected = changed_at;
                        static_cast<void>(mode_changed_at_ns.compare_exchange_strong(
                            expected, 0));
                    } else if (!too_soon) {
                        // Claim only when the repaint can actually be queued.
                        // The old code cleared this before testing the 3-second
                        // floor, silently dropping static mode changes.
                        auto expected = changed_at;
                        if (mode_changed_at_ns.compare_exchange_strong(expected, 0)) {
                            static_cast<void>(backend->cancel_pending_latest());
                            const auto selected_mode = *pinned;
                            // A complete mono-quality transition must erase
                            // the preceding colour pigment, not merely redraw
                            // the same RGB scene with a partial UI waveform.
                            // Keep the full pigment actuator while the backend
                            // output contract flattens every copied pixel.
                            const auto repaint_mode =
                                policy.override_mode() ==
                                        rm::android::PolicyOverride::mono_quality
                                    ? rm::android::UpdateMode::color_full
                                    : selected_mode;
                            const bool complete_scan_frame =
                                rm::android::is_complete_scan_override(
                                    policy.override_mode());
                            const std::vector<rm::android::Rect> whole{
                                {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                                 static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                            std::string error;
                            bool panel_queued = false;
                            const auto sequence = present_epoch + 1U;
                            const bool ok = backend->enqueue_latest(
                                differ.last_frame(), whole, *last_pixel_format,
                                repaint_mode,
                                sequence, {}, true, false,
                                interaction_generation.load(std::memory_order_acquire),
                                error, &panel_queued, color_adjustment,
                                make_panel_context(
                                    false, rm::android::FullRefreshCause::mode_change,
                                    complete_scan_frame
                                        ? full_gpu_cleanup
                                        : rm::android::PanelCleanupMethod::none));
                            if (ok && repaint_mode ==
                                          rm::android::UpdateMode::color_full)
                                policy.mark_full_refresh_pending();
                            if (ok && panel_queued) {
                                present_epoch = sequence;
                                last_mode_repaint_ns = now;
                                std::cerr << "waveform queued: "
                                          << rm::android::update_mode_name(
                                                 repaint_mode)
                                          << " (mode switch to "
                                          << rm::android::update_mode_name(
                                                 selected_mode)
                                          << ")\n";
                            } else {
                                if (!ok) std::cerr << "mode switch: " << error << '\n';
                                // Preserve a newer request if one arrived while
                                // this attempt ran; otherwise retry this one
                                // after the normal settle window.
                                std::uint64_t cleared = 0;
                                static_cast<void>(mode_changed_at_ns.compare_exchange_strong(
                                    cleared, steady_now_ns()));
                            }
                        }
                    }
                }
            }
            if (input_refresh_requested.exchange(false)) {
                // The contact edge is itself the request. Do not wait for an
                // Android frame: refresh the complete canonical image now,
                // while still leaving refresh_requested armed as a fallback
                // when no canonical frame exists yet.
                std::lock_guard lock(present_mutex);
                if (!refresh_requested.exchange(false)) continue;
                if (!differ.is_initialized() || !last_pixel_format) {
                    refresh_requested = true;
                    continue;
                }
                static_cast<void>(backend->cancel_pending_latest());
                const std::vector<rm::android::Rect> whole{
                    {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                     static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                std::string error;
                bool panel_queued = false;
                const auto sequence = present_epoch + 1U;
                const bool accepted = backend->enqueue_latest(
                    differ.last_frame(), whole, *last_pixel_format,
                    rm::android::UpdateMode::color_full, sequence, {}, true, false,
                    interaction_generation.load(std::memory_order_acquire), error,
                    &panel_queued, color_adjustment,
                    make_panel_context(
                        false, rm::android::FullRefreshCause::manual));
                if (!accepted) {
                    refresh_requested = true;
                    std::cerr << "pen refresh input: " << error << '\n';
                    continue;
                }
                policy.mark_full_refresh_pending();
                if (!panel_queued) {
                    refresh_requested = true;
                    std::cerr << "pen refresh input: retained for next eligible frame\n";
                    continue;
                }
                present_epoch = sequence;
                std::cerr << "waveform queued: color-full (pen refresh input)\n";
                continue;
            }
            if (immediate_refresh_requested.exchange(false)) {
                // A frame may already be on its way; give the normal path a brief
                // chance to serve the request so the screen is not refreshed twice.
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                if (!refresh_requested.load()) continue;
                std::lock_guard lock(present_mutex);
                if (!refresh_requested.exchange(false)) continue;
                if (!differ.is_initialized() || !last_pixel_format) continue;
                static_cast<void>(backend->cancel_pending_latest());
                const std::vector<rm::android::Rect> whole{
                    {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                     static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                std::string error;
                bool panel_queued = false;
                const auto sequence = present_epoch + 1U;
                const bool accepted = backend->enqueue_latest(
                        differ.last_frame(), whole, *last_pixel_format,
                        rm::android::UpdateMode::color_full, sequence, {}, true, false,
                        interaction_generation.load(std::memory_order_acquire), error,
                        &panel_queued, color_adjustment,
                        make_panel_context(
                            false, rm::android::FullRefreshCause::manual));
                if (!accepted) {
                    std::cerr << "explicit refresh: " << error << '\n';
                    continue;
                }
                policy.mark_full_refresh_pending();
                if (!panel_queued) {
                    std::cerr << "explicit refresh: retained for next eligible frame\n";
                    continue;
                }
                present_epoch = sequence;
                std::cerr << "waveform queued: color-full (explicit refresh)\n";
                continue;
            }

            // A per-app tap threshold is an interaction trigger, not a timer.
            // Wait for proof that the threshold tap changed visible RGB, then
            // wait for that actual frame stream to settle. Unchanged taps,
            // repeated producer buffers and idle clocks therefore cannot
            // flash the panel on their own.
            if (tap_refresh_seen_generation !=
                    tap_refresh_handled_generation) {
                const auto canceled = tap_refresh_cancel_generation.load(
                    std::memory_order_acquire);
                if (canceled >= tap_refresh_seen_generation) {
                    tap_refresh_handled_generation =
                        tap_refresh_seen_generation;
                    tap_refresh_waiting_for_exact = false;
                } else {
                    const auto changed_ns =
                        last_canonical_change_ns.load(std::memory_order_acquire);
                    const auto now = steady_now_ns();
                    if (!tap_refresh_content_qualified &&
                        rm::android::tap_refresh_response_qualifies(
                            tap_refresh_baseline_ns,
                            tap_refresh_requested_ns, changed_ns,
                            kTapResponseWindowNs)) {
                        tap_refresh_content_qualified = true;
                    }
                    if (!tap_refresh_content_qualified &&
                        now > tap_refresh_requested_ns &&
                        now - tap_refresh_requested_ns >
                            kTapResponseWindowNs) {
                        tap_refresh_handled_generation =
                            tap_refresh_seen_generation;
                        tap_refresh_waiting_for_exact = false;
                        std::cerr << "tap-count refresh skipped: no visible "
                                     "response for generation="
                                  << tap_refresh_seen_generation << '\n';
                        continue;
                    }
                    const auto quiet_since = std::max(
                        tap_refresh_requested_ns, changed_ns);
                    const bool input_active =
                        ink_stroke_active.load(std::memory_order_acquire) ||
                        touch_finger_down.load(std::memory_order_acquire) ||
                        touch_drag_active.load(std::memory_order_acquire);
                    if (tap_refresh_content_qualified && !input_active &&
                        !frame_receive_in_flight.load(std::memory_order_acquire) &&
                        now >= quiet_since &&
                        now - quiet_since >= kRegionRefreshQuietNs) {
                        std::lock_guard lock(present_mutex);
                        drain_panel_completions();
                        const auto confirmed_generation =
                            tap_refresh_request_generation.load(
                                std::memory_order_acquire);
                        const auto confirmed_canceled =
                            tap_refresh_cancel_generation.load(
                                std::memory_order_acquire);
                        const auto confirmed_change =
                            last_canonical_change_ns.load(
                                std::memory_order_acquire);
                        const auto confirmed_now = steady_now_ns();
                        const auto confirmed_quiet_since = std::max(
                            tap_refresh_requested_ns, confirmed_change);
                        const auto panel = backend->panel_queue();
                        if (confirmed_generation ==
                                tap_refresh_seen_generation &&
                            confirmed_canceled < confirmed_generation &&
                            confirmed_change == changed_ns &&
                            !frame_receive_in_flight.load(
                                std::memory_order_acquire) &&
                            !touch_finger_down.load(std::memory_order_acquire) &&
                            !touch_drag_active.load(std::memory_order_acquire) &&
                            !ink_stroke_active.load(std::memory_order_acquire) &&
                            !motion.active() &&
                            confirmed_now >= confirmed_quiet_since &&
                            confirmed_now - confirmed_quiet_since >=
                                kRegionRefreshQuietNs &&
                            !panel.executing && !panel.pending &&
                            !panel.interaction_active && last_pixel_format) {
                            if (!differ.is_exact()) {
                                if (!tap_refresh_waiting_for_exact &&
                                    !pending_exact_cleanup) {
                                    std::string push_error;
                                    if (!server.push_exact_repaint(push_error)) {
                                        std::cerr << "tap-count exact repaint: "
                                                  << push_error << '\n';
                                    } else {
                                        tap_refresh_waiting_for_exact = true;
                                        std::cerr << "tap-count refresh requested exact "
                                                     "canonical frame: generation="
                                                  << confirmed_generation << '\n';
                                    }
                                }
                            } else {
                                const std::vector<rm::android::Rect> whole{
                                    {0, 0,
                                     static_cast<std::int32_t>(
                                         rm::android::kDisplayWidth),
                                     static_cast<std::int32_t>(
                                         rm::android::kDisplayHeight)}};
                                std::string error;
                                bool panel_queued = false;
                                const auto sequence = present_epoch + 1U;
                                const bool accepted = backend->enqueue_latest(
                                    differ.last_frame(), whole,
                                    *last_pixel_format,
                                    rm::android::UpdateMode::color_full,
                                    sequence, {}, true, true,
                                    interaction_generation.load(
                                        std::memory_order_acquire),
                                    error, &panel_queued, color_adjustment,
                                    make_panel_context(
                                        true,
                                        rm::android::FullRefreshCause::tap_count));
                                if (!accepted) {
                                    std::cerr << "tap-count refresh: " << error
                                              << '\n';
                                } else if (panel_queued) {
                                    policy.mark_full_refresh_pending();
                                    present_epoch = sequence;
                                    tap_refresh_handled_generation =
                                        confirmed_generation;
                                    tap_refresh_waiting_for_exact = false;
                                    std::cerr << "waveform queued: color-full "
                                                 "(tap-count endpoint, generation="
                                              << confirmed_generation << ")\n";
                                    continue;
                                }
                            }
                        }
                    }
                }
            }

            // SystemUI's binary shade endpoint and E-Ink Center's bounded
            // sheet refresh are complete only after their layout frames have
            // crossed FrameServer. Do not attach either request to the next
            // possibly-intermediate frame. Re-present the canonical endpoint
            // after host-observed quiet; the sheet uses a much shorter window
            // because it has no animation and arrives at final geometry.
            if (settled_seen_generation != settled_handled_generation &&
                settled_queued_sequence == 0) {
                auto startup_clean_completed =
                    startup_final_clean_completed_ns.load(
                        std::memory_order_acquire);
                const auto now = steady_now_ns();
                if (rm::android::startup_clean_subsumes_home_refresh(
                        settled_request.kind, now,
                        last_settled_content_change_ns.load(
                            std::memory_order_acquire),
                        startup_clean_completed,
                        startup_final_clean_content_activity_ns.load(
                            std::memory_order_acquire),
                        5'000'000'000ULL)) {
                    // Consume this boot-scoped completion token even if a
                    // newer Home request arrives inside the same grace window.
                    startup_final_clean_completed_ns.compare_exchange_strong(
                        startup_clean_completed, 0,
                        std::memory_order_acq_rel);
                    settled_handled_generation = settled_seen_generation;
                    std::cerr << "settled Home refresh subsumed by startup clean: generation="
                              << settled_handled_generation << '\n';
                }
            }
            if (settled_seen_generation != settled_handled_generation &&
                settled_queued_sequence == 0) {
                const auto now = steady_now_ns();
                const auto frame_activity =
                    settled_request_activity_ns(settled_request);
                const auto quiet_since = std::max(settled_requested_at_ns, frame_activity);
                const auto quiet_ns = settled_request_tracks_region(settled_request)
                    ? kRegionRefreshQuietNs
                    : static_cast<std::uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(
                              options.settled_refresh_quiet).count());
                const bool required_activity_observed =
                    !settled_request_requires_activity(settled_request) ||
                    frame_activity != 0;
                const bool touch_active =
                    touch_finger_down.load(std::memory_order_acquire) ||
                    touch_drag_active.load(std::memory_order_acquire);
                if (required_activity_observed && !touch_active &&
                    !frame_receive_in_flight.load(std::memory_order_acquire) &&
                    now >= quiet_since && now - quiet_since >= quiet_ns) {
                    std::lock_guard lock(present_mutex);
                    drain_panel_completions();
                    const auto confirmed_generation =
                        settled_refresh_generation.load(std::memory_order_acquire);
                    const auto confirmed_activity =
                        settled_request_activity_ns(settled_request);
                    const bool confirmed_required_activity =
                        !settled_request_requires_activity(settled_request) ||
                        confirmed_activity != 0;
                    const auto confirmed_now = steady_now_ns();
                    const auto panel = backend->panel_queue();
                    const bool mono_region_refresh = settled_request.kind ==
                        rm::android::SettledRefreshKind::mono_quality_region;
                    const bool existing_terminal_owner =
                        rm::android::settled_refresh_waits_for_terminal_owner(
                            motion.active(), deferred.active(),
                            animation_exact_probe_pending,
                            pending_exact_cleanup.has_value(),
                            activity_refresh.active() && activity_refresh.earned(),
                            reader_refresh.due());
                    if (confirmed_generation == settled_seen_generation &&
                        confirmed_required_activity &&
                        confirmed_activity == frame_activity &&
                        !frame_receive_in_flight.load(std::memory_order_acquire) &&
                        confirmed_now >= quiet_since &&
                        confirmed_now - quiet_since >= quiet_ns &&
                        !touch_finger_down.load(std::memory_order_acquire) &&
                        !touch_drag_active.load(std::memory_order_acquire) &&
                        !existing_terminal_owner &&
                        !panel.executing &&
                        (!mono_region_refresh || !panel.pending) &&
                        differ.is_initialized() && last_pixel_format) {
                        // A whole-panel refresh safely subsumes pending damage.
                        // A bounded refresh cannot: wait for ordinary pending
                        // work to finish so no pixels outside the sheet are
                        // discarded from the panel queue.
                        if (!mono_region_refresh)
                            static_cast<void>(backend->cancel_pending_latest());
                        const bool region_refresh = mono_region_refresh;
                        const std::vector<rm::android::Rect> damage{
                            region_refresh ? settled_request.region : whole_panel};
                        const auto refresh_mode = region_refresh
                            ? rm::android::UpdateMode::mono_quality
                            : rm::android::UpdateMode::color_full;
                        std::string error;
                        bool panel_queued = false;
                        const auto sequence = present_epoch + 1U;
                        const bool accepted = backend->enqueue_latest(
                            differ.last_frame(), damage, *last_pixel_format,
                            refresh_mode, sequence, {}, true, false,
                            interaction_generation.load(std::memory_order_acquire), error,
                            &panel_queued, color_adjustment,
                            make_panel_context(
                                false, region_refresh
                                    ? rm::android::FullRefreshCause::none
                                    : rm::android::FullRefreshCause::manual));
                        if (!accepted) {
                            std::cerr << "settled endpoint refresh: " << error << '\n';
                        } else if (panel_queued) {
                            if (!region_refresh) policy.mark_full_refresh_pending();
                            present_epoch = sequence;
                            settled_queued_generation = settled_seen_generation;
                            settled_queued_activity_ns = frame_activity;
                            settled_queued_sequence = sequence;
                            settled_queued_request = settled_request;
                            completed_settled_sequence.store(0,
                                                             std::memory_order_release);
                            watched_settled_sequence.store(sequence,
                                                           std::memory_order_release);
                            if (region_refresh) {
                                const auto& region = settled_request.region;
                                std::cerr << "waveform queued: mono-quality (settled region "
                                          << region.x << ',' << region.y << ' '
                                          << region.width << 'x' << region.height
                                          << ", quiet_ms="
                                          << kRegionRefreshQuietNs / 1'000'000ULL << ")\n";
                            } else if (settled_request.kind ==
                                       rm::android::SettledRefreshKind::
                                           full_panel_region_endpoint) {
                                const auto& region = settled_request.region;
                                std::cerr << "waveform queued: color-full (settled region endpoint "
                                          << region.x << ',' << region.y << ' '
                                          << region.width << 'x' << region.height
                                          << ", quiet_ms="
                                          << kRegionRefreshQuietNs / 1'000'000ULL << ")\n";
                            } else {
                                std::cerr << "waveform queued: color-full (settled endpoint, quiet_ms="
                                          << options.settled_refresh_quiet.count() << ")\n";
                            }
                        }
                    }
                }
            }

            // A foreground colour transaction accrues only successfully
            // submitted, non-strip changed pixels. Elapsed time cannot earn a
            // refresh: the first launch clean becomes eligible only after real
            // content changed, and repeated cleans still require the configured
            // panel-equivalent debt. The short trailing quiet check merely
            // proves that the incoming frame stream reached an endpoint.
            // Status-bar ticks are excluded.
            {
                std::lock_guard lock(present_mutex);
                drain_panel_completions();
                const auto now = steady_now_ns();
                const bool input_active =
                    ink_stroke_active.load(std::memory_order_acquire) ||
                    touch_finger_down.load(std::memory_order_acquire) ||
                    touch_drag_active.load(std::memory_order_acquire) ||
                    motion.active() || deferred.active() ||
                    animation_exact_probe_pending;
                const auto panel = backend->panel_queue();
                // Ordinary work is replaceable. A cleanup endpoint may be
                // requested while it executes so the exact result replaces
                // queued loading frames. Full/terminal work remains a blocker.
                const bool panel_busy = panel.interaction_active ||
                    panel.full_refresh_owed || panel.executing_terminal ||
                    panel.pending_terminal;
                const bool frame_in_flight =
                    frame_receive_in_flight.load(std::memory_order_acquire);
                if (activity_refresh.active()) {
                    const auto drag_started =
                        activity_drag_started_ns.load(std::memory_order_acquire);
                    const bool new_drag = drag_started != 0 &&
                                          drag_started != activity_drag_seen_ns;
                    if (new_drag) {
                        if (activity_refresh.discard_interaction())
                            std::cerr << "foreground activity delegated scroll to motion: "
                                         "generation="
                                      << activity_refresh.generation() << '\n';
                        activity_drag_seen_ns = drag_started;
                    }
                    if (!rm::android::is_activity_refresh_override(
                            policy.override_mode())) {
                        activity_refresh.cancel();
                        clear_exact_cleanup_owner(ExactCleanupOwner::activity);
                    } else {
                        const bool endpoint_settled = activity_refresh.settled(
                            now, input_active, panel_busy, frame_in_flight);
                        if (endpoint_settled && !pending_exact_cleanup) {
                            std::string push_error;
                            if (!server.push_exact_repaint(push_error)) {
                                std::cerr << "foreground activity exact repaint: "
                                          << push_error << '\n';
                            } else {
                                pending_exact_cleanup = PendingExactCleanup{
                                    ExactCleanupOwner::activity,
                                    cleanup_method_for(
                                        policy.override_mode(),
                                        rm::android::FullRefreshCause::activity_debt),
                                    activity_refresh.generation()};
                                exact_audit_owed = false;
                                std::cerr
                                    << "foreground activity requested exact composition: "
                                       "generation="
                                    << activity_refresh.generation() << " cleanup="
                                    << rm::android::panel_cleanup_method_name(
                                           pending_exact_cleanup->method)
                                    << "\n";
                            }
                        }
                    }
                }
                // Activity has first refusal on a shared exact endpoint. If it
                // did not request one, a due reader cadence may do so using the
                // same canonical-frame and input-idle gates.
                if (!pending_exact_cleanup &&
                    reader_refresh.settled(
                        now, input_active, panel_busy, frame_in_flight)) {
                    std::string push_error;
                    if (!server.push_exact_repaint(push_error)) {
                        std::cerr << "reader exact repaint: " << push_error << '\n';
                    } else {
                        pending_exact_cleanup = PendingExactCleanup{
                            ExactCleanupOwner::reader,
                            cleanup_method_for(
                                policy.override_mode(),
                                rm::android::FullRefreshCause::reader_debt),
                            reader_refresh.generation()};
                        exact_audit_owed = false;
                        std::cerr << "reader requested exact composition: generation="
                                  << reader_refresh.generation() << " pages="
                                  << reader_refresh.pages_since_clean()
                                  << " cleanup="
                                  << rm::android::panel_cleanup_method_name(
                                         pending_exact_cleanup->method)
                                  << '\n';
                    }
                }
            }

            // Pigment debt used to be checked only while consuming a guest
            // frame. The last exact re-paint normally arrives ~180 ms after an
            // interaction, earlier than the 500 ms quiet gate, and no later
            // frame is guaranteed. Consequently an earned cleanup could wait
            // forever while the visible panel became progressively dirtier.
            // The existing 50-ms refresh worker is the natural event source:
            // Policy supplies one absolute deadline, and we enqueue exactly
            // one automatic full-colour job once the panel and input are idle.
            {
                std::lock_guard lock(present_mutex);
                drain_panel_completions();
                const auto deadline = content_debt_seen
                    ? policy.automatic_full_refresh_deadline()
                    : std::optional<std::uint64_t>{};
                const auto now = steady_now_ns();
                const bool input_active =
                    ink_stroke_active.load(std::memory_order_acquire) ||
                    touch_finger_down.load(std::memory_order_acquire) ||
                    touch_drag_active.load(std::memory_order_acquire) ||
                    motion.active() || deferred.active() ||
                    animation_exact_probe_pending ||
                    pending_exact_cleanup.has_value();
                const auto panel_state = backend->panel_queue();
                // The panel owner can still hold a full refresh that was
                // accepted and then cancelled by an interaction. Policy keeps
                // its pending flag until one completes, so without this the
                // obligation and the scheduler would wait for each other.
                const bool owed_and_idle = panel_state.full_refresh_owed &&
                    !panel_state.executing && !panel_state.pending &&
                    !panel_state.interaction_active && !input_active;
                // One exact tail can serve both an owed audit and a cleanup
                // that cannot start without a verified canonical image.
                // Materialize the deadline once rather than dereferencing the
                // optional in each test.
                const auto deadline_value =
                    deadline.value_or(std::numeric_limits<std::uint64_t>::max());
                const bool deadline_reached = now >= deadline_value;
                const bool needs_exact_frame =
                    !differ.is_exact() &&
                    (exact_audit_owed || owed_and_idle || deadline_reached);
                if (needs_exact_frame && !input_active &&
                    !pending_exact_cleanup) {
                    std::string push_error;
                    if (!server.push_exact_repaint(push_error)) {
                        std::cerr << "exact repaint request: " << push_error << '\n';
                    } else {
                        exact_audit_owed = false;
                    }
                }
                if (!deadline_reached || input_active) {
                    automatic_refresh_waiting_for_exact = false;
                    if (owed_and_idle && differ.is_exact() && last_pixel_format &&
                        !pending_exact_cleanup) {
                        // Re-enqueue the obligation itself. It is not new debt,
                        // so it keeps the original automatic classification.
                        const std::vector<rm::android::Rect> whole{
                            {0, 0,
                             static_cast<std::int32_t>(rm::android::kDisplayWidth),
                             static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                        std::string error;
                        bool panel_queued = false;
                        const auto sequence = present_epoch + 1U;
                        if (backend->enqueue_latest(
                                differ.last_frame(), whole, *last_pixel_format,
                                rm::android::UpdateMode::color_full, sequence, {}, true,
                                true,
                                interaction_generation.load(std::memory_order_acquire),
                                error, &panel_queued, color_adjustment,
                                make_panel_context(
                                    false, policy.pending_full_refresh_cause(),
                                    cleanup_method_for(
                                        policy.override_mode(),
                                        policy.pending_full_refresh_cause()))) &&
                            panel_queued) {
                            present_epoch = sequence;
                            std::cerr << "waveform queued: color-full "
                                         "(owed refresh reconciled)\n";
                        }
                    }
                } else if (!differ.is_exact()) {
                    if (!automatic_refresh_waiting_for_exact) {
                        automatic_refresh_waiting_for_exact = true;
                        std::cerr << "automatic refresh: requested an exact canonical frame\n";
                    }
                } else if (last_pixel_format && !pending_exact_cleanup) {
                    automatic_refresh_waiting_for_exact = false;
                    if (!panel_state.executing && !panel_state.pending &&
                        !panel_state.interaction_active) {
                        const std::vector<rm::android::Rect> whole{
                            {0, 0,
                             static_cast<std::int32_t>(rm::android::kDisplayWidth),
                             static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                        std::string error;
                        bool panel_queued = false;
                        const auto sequence = present_epoch + 1U;
                        const bool accepted = backend->enqueue_latest(
                            differ.last_frame(), whole, *last_pixel_format,
                            rm::android::UpdateMode::color_full, sequence, {}, true,
                            true,
                            interaction_generation.load(std::memory_order_acquire),
                            error, &panel_queued, color_adjustment,
                            make_panel_context(
                                false, policy.pending_full_refresh_cause(),
                                cleanup_method_for(
                                    policy.override_mode(),
                                    policy.pending_full_refresh_cause())));
                        if (!accepted) {
                            std::cerr << "automatic refresh: " << error << '\n';
                        } else if (panel_queued) {
                            policy.mark_full_refresh_pending();
                            present_epoch = sequence;
                            std::cerr << "waveform queued: color-full "
                                         "(automatic ghost-debt, idle)\n";
                        }
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    std::thread standby_thread([&] {
        const auto expected = static_cast<std::size_t>(rm::android::kDisplayStride) *
                              rm::android::kDisplayHeight;
        const auto request_state = [&] {
            std::string state;
            std::ifstream input(options.standby_request);
            if (input) std::getline(input, state);
            return state;
        };
        const auto process_request = [&] {
            // The watcher receives every atomic create/rename in this runtime
            // directory, including the separate power-edge latch.
            sync_standby_freeze();
            const auto state = request_state();
            if (state.empty()) return;
            // Removing the request acknowledges it, so a caller that must not
            // race the panel (the suspend hook) can simply wait for the file
            // to disappear.
            const auto acknowledge = [&] {
                ::unlink(options.standby_request.c_str());
            };
            if (state == "show") {
                std::vector<std::byte> image(expected);
                std::vector<std::byte> overlay;
                bool selected = false;
                bool overlay_ready = false;
                // A user selection is authoritative. The old order preferred
                // the transparent marker whenever a canonical frame existed,
                // which made the chosen image appear only intermittently
                // (normally after a displayd restart). Atomic host promotion
                // guarantees this read sees either the old or the new complete
                // frame, never a partially copied replacement.
                if (rm::android::standby_frame_has_exact_size(
                        options.standby_image, expected)) {
                    std::ifstream image_file(options.standby_image, std::ios::binary);
                    image_file.read(reinterpret_cast<char*>(image.data()),
                                    static_cast<std::streamsize>(expected));
                    selected = static_cast<std::size_t>(image_file.gcount()) == expected;
                    if (!selected)
                        std::cerr << "standby: selected image changed while being read\n";
                } else if (std::filesystem::exists(options.standby_image)) {
                    std::cerr << "standby: selected image is not exactly one full frame\n";
                }

                // With no custom selection, preserve the pixels most recently
                // submitted to the panel and add the packaged transparent
                // standby marker. SurfaceFlinger may publish an all-black
                // screen-off buffer before this request reaches displayd; the
                // Android differ is therefore not authoritative for what the
                // glass is actually showing at this lifecycle boundary.
                if (!selected) {
                    const auto overlay_bytes =
                        static_cast<std::size_t>(rm::android::kDisplayWidth) *
                        rm::android::kDisplayHeight * 4U;
                    std::ifstream overlay_file(options.standby_overlay, std::ios::binary);
                    if (overlay_file) {
                        overlay.resize(overlay_bytes);
                        overlay_file.read(reinterpret_cast<char*>(overlay.data()),
                                          static_cast<std::streamsize>(overlay_bytes));
                        overlay_ready =
                            static_cast<std::size_t>(overlay_file.gcount()) ==
                            overlay_bytes;
                        if (!overlay_ready) {
                            std::cerr << "standby: overlay is not exactly one RGBA frame\n";
                        }
                    }
                }
                if (!selected && !overlay_ready) {
                    std::cerr << "standby: no selected image and no valid default overlay\n";
                    acknowledge();
                    return;
                }
                if (selected)
                    std::cerr << "standby: presenting selected image\n";
                else
                    std::cerr << "standby: presenting default transparent overlay\n";
                const std::vector<rm::android::Rect> whole{
                    {0, 0, static_cast<std::int32_t>(rm::android::kDisplayWidth),
                     static_cast<std::int32_t>(rm::android::kDisplayHeight)}};
                // Nothing already queued may repaint over the standby image
                // during its final colour cycle.  A job that has already left
                // a deferred queue is invalidated by the epoch increment
                // below; the presentation mutex keeps it parked until then.
                deferred_present.cancel();
                deferred.cancel();
                std::unique_lock lock(present_mutex);
                if constexpr (rm::android::kRequiresFrozenStandbyBase)
                    standby_frame_parked.store(true, std::memory_order_release);
                std::string error;
                const auto update_started = std::chrono::steady_clock::now();
                const bool presented = selected
                    ? backend->update(image, whole,
                                      rm::android::PixelFormat::xrgb8888,
                                      rm::android::UpdateMode::color_full,
                                      0, error)
                    : backend->present_standby_overlay(overlay, 0, error);
                if (!presented) {
                    if constexpr (rm::android::kRequiresFrozenStandbyBase)
                        standby_frame_parked.store(false, std::memory_order_release);
                    std::cerr << "standby: " << error << '\n';
                    acknowledge();
                    return;
                }
                if constexpr (rm::android::kRequiresFrozenStandbyBase)
                    std::cerr << "standby: Move standby frame owns panel until screen-on\n";
                ++present_epoch;
                metrics.record_full_refresh(false);
                // The panel no longer matches the differ's reference, so make
                // the next real frame a full repaint.
                differ.reset();
                policy.reset_after_resume();

                // Quill's owner now waits for the vendor queue's physical idle
                // boundary. Retain the longer standby guard for the final
                // visible pigment/PMIC settle before sleepd is allowed to tear
                // down the display process. Delay the file acknowledgement so
                // sleepd cannot terminate that owner thread halfway through
                // the visible colour settle.  Re-read the request while
                // waiting: a screen-on "clear" supersedes this show and must
                // never be unlinked as though it were our acknowledgement.
                const auto submitted = std::chrono::steady_clock::now();
                const auto deadline = submitted + options.standby_settle;
                while (running && std::chrono::steady_clock::now() < deadline) {
                    if (request_state() != "show") {
                        std::cerr << "standby: colour settle cancelled by a newer request\n";
                        return;
                    }
                    const auto remaining = deadline - std::chrono::steady_clock::now();
                    std::this_thread::sleep_for(std::min(
                        std::chrono::duration_cast<std::chrono::milliseconds>(remaining),
                        std::chrono::milliseconds(50)));
                }
                if (!running || request_state() != "show") return;
                const auto settled = std::chrono::steady_clock::now();
                std::cerr << "standby: colour-full settled total_ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                 settled - update_started).count()
                          << " post_submit_ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                 settled - submitted).count() << '\n';
                acknowledge();
            } else if (state == "clear") {
                if constexpr (rm::android::kRequiresFrozenStandbyBase) {
                    standby_frame_parked.store(false, std::memory_order_release);
                    sync_standby_freeze();
                }
                refresh_requested = true;
                acknowledge();
            } else {
                acknowledge();
            }
        };

        process_request();
        const auto request_path = std::filesystem::path(options.standby_request);
        const auto parent = request_path.parent_path().empty()
                                ? std::filesystem::path(".") : request_path.parent_path();
        const int notify_fd = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        const int watch = notify_fd < 0 ? -1 : ::inotify_add_watch(
            notify_fd, parent.c_str(), IN_CLOSE_WRITE | IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
        if (watch < 0) std::cerr << "standby: inotify unavailable; using slow fallback\n";
        std::array<char, 4096> events{};
        while (running) {
            if (watch < 0) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                process_request();
                continue;
            }
            pollfd descriptor{notify_fd, POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, 1000);
            if (ready < 0 && errno != EINTR) break;
            if (ready > 0) {
                while (::read(notify_fd, events.data(), events.size()) > 0) {
                }
                process_request();
            }
        }
        if (watch >= 0) static_cast<void>(::inotify_rm_watch(notify_fd, watch));
        if (notify_fd >= 0) ::close(notify_fd);
    });

    std::thread ink_thread([&] {
        // Scheduling jitter under load (SurfaceFlinger bursts, reclaim) showed
        // up as a 112 ms p99 dispatch age against a 1.2 ms p50. A modest
        // real-time priority keeps the nib-to-Quill path scheduled; failure is
        // non-fatal (logged once) so unprivileged test runs still work.
        {
            sched_param rt{};
            rt.sched_priority = 10;
            if (::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &rt) != 0)
                std::cerr << "ink: SCHED_FIFO unavailable; continuing best-effort\n";
        }
        constexpr std::size_t max_batch_events = 256;
        constexpr std::uint64_t idle_stroke_ns = 40'000'000ULL;
        // The previous 5-12 ms window was large enough to become visible at
        // the nib. Keep the first segment immediate and cap steady-stroke
        // coalescing at 1-6 ms; backend EWMA still expands the window when
        // Quill is expensive (measured ink-draw p50 is ~0.4 ms, so a 1 ms
        // floor keeps amortization without a visible wait).
        constexpr std::uint64_t minimum_batch_ns = 1'000'000ULL;
        constexpr std::uint64_t maximum_batch_ns = 6'000'000ULL;
        // Nib prediction: extend the drawn stroke along the measured pen
        // velocity so the ink meets the nib instead of trailing it by the
        // digitizer interval + coalesce window + panel dispatch. The synthetic
        // segment is accepted into the overlay like any host ink, so its
        // pixels are always rewritten from the app frame when the overlay
        // retires - a misprediction is cleaned up by the existing machinery.
        // Disabled by default: extrapolating past the nib paints ink the pen
        // has not reached, and on a curve those leads survive as hairs along
        // the outside of the stroke until the app's own render replaces them,
        // which reads as a frayed, dirty line. Kept because it is the only
        // lever left for closing the remaining nib gap, and a conservative
        // variant (straight segments only, short horizon) may be worth
        // revisiting. RM_DISPLAYD_INK_PREDICT_MS enables it.
        const auto predict_horizon_ns = [] {
            const char* value = std::getenv("RM_DISPLAYD_INK_PREDICT_MS");
            std::uint64_t horizon_ms = 0;
            if (value != nullptr) {
                char* end = nullptr;
                const auto parsed = std::strtoul(value, &end, 10);
                if (end != value) horizon_ms = std::min<unsigned long>(parsed, 30UL);
            }
            return horizon_ms * 1'000'000ULL;
        }();
        constexpr std::int32_t predict_max_px = 48;
        constexpr std::int32_t predict_min_step_px = 2;
        struct PredictState {
            bool valid{};
            rm::android::Point previous{};
            rm::android::Point newest{};
            std::uint64_t previous_ns{};
            std::uint64_t newest_ns{};
        };
        PredictState predict{};
        const auto valid_event = [](const rm::android::InkEventWire& event) {
            if (!rm::android::valid_ink_event_header(event)) return false;
            return event.kind != rm::android::InkEventKind::segment ||
                   (event.width_px > 0 && event.width_px <= 32);
        };
        std::vector<rm::android::InkEventWire> events;
        std::vector<rm::android::InkEventWire> segments;
        events.reserve(max_batch_events);
        segments.reserve(max_batch_events);
        std::uint64_t last_segment_dispatch_ns = 0;
        std::uint64_t backend_ewma_ns = 0;
        std::uint64_t stroke_start_ns = 0;
        std::uint64_t last_input_ns = 0;
        std::uint64_t maximum_input_gap_ns = 0;
        std::uint64_t stroke_segments = 0;
        const auto observe_event = [&](const rm::android::InkEventWire& observed,
                                       std::uint64_t received_ns) {
            last_ink_activity_ns.store(received_ns, std::memory_order_relaxed);
            const auto delivery_ns = observed.observed_time_ns >= observed.event_time_ns
                                         ? observed.observed_time_ns - observed.event_time_ns
                                         : 0;
            switch (observed.kind) {
            case rm::android::InkEventKind::stroke_begin:
                stroke_start_ns = observed.event_time_ns;
                last_input_ns = observed.event_time_ns;
                maximum_input_gap_ns = 0;
                stroke_segments = 0;
                metrics.record_ink_input(0, delivery_ns);
                break;
            case rm::android::InkEventKind::segment: {
                const auto gap = last_input_ns != 0 && observed.event_time_ns >= last_input_ns
                                     ? observed.event_time_ns - last_input_ns
                                     : 0;
                maximum_input_gap_ns = std::max(maximum_input_gap_ns, gap);
                last_input_ns = observed.event_time_ns;
                ++stroke_segments;
                metrics.record_ink_input(gap, delivery_ns);
                break;
            }
            case rm::android::InkEventKind::stroke_end:
                metrics.record_ink_stroke(
                    maximum_input_gap_ns,
                    stroke_start_ns != 0 && observed.event_time_ns >= stroke_start_ns
                        ? observed.event_time_ns - stroke_start_ns : 0,
                    stroke_segments);
                stroke_start_ns = 0;
                last_input_ns = 0;
                maximum_input_gap_ns = 0;
                stroke_segments = 0;
                break;
            case rm::android::InkEventKind::frame_commit:
                metrics.record_ink_commit(
                    observed.duration_ns,
                    received_ns >= observed.observed_time_ns
                        ? received_ns - observed.observed_time_ns : 0,
                    observed.detail);
                break;
            case rm::android::InkEventKind::panel_refresh:
                break;
            case rm::android::InkEventKind::clear:
            case rm::android::InkEventKind::session_start:
                break;
            }
        };
        while (running) {
            rm::android::InkEventWire event{};
            const auto count = ::recv(ink_fd, &event, sizeof(event), 0);
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            if (count != static_cast<ssize_t>(sizeof(event)) || !valid_event(event)) continue;

            const auto batch_begin_ns = steady_now_ns();
            observe_event(event, batch_begin_ns);
            if (event.kind == rm::android::InkEventKind::panel_refresh) {
                request_input_refresh();
                continue;
            }
            if (event.kind != rm::android::InkEventKind::segment) {
                std::vector<rm::android::Rect> retired_damage;
                {
                    std::lock_guard lock(ink_overlay_mutex);
                    if (event.kind == rm::android::InkEventKind::clear ||
                        event.kind == rm::android::InkEventKind::session_start)
                        retired_damage = ink_overlay.pending_damage();
                    ink_overlay.accept(event);
                }
                synchronize_ink_frame_gate(event.kind, std::move(retired_damage));
                // A stroke boundary makes the next segment latency-critical,
                // even when the pen starts again inside the ordinary 40 ms
                // idle heuristic.
                last_segment_dispatch_ns = 0;
                continue;
            }
            const bool first_segment_immediate =
                last_segment_dispatch_ns == 0 ||
                batch_begin_ns - last_segment_dispatch_ns >= idle_stroke_ns;
            events.clear();
            events.push_back(event);
            // Preserve immediate ink onset after an idle/stroke boundary. Once
            // drawing is underway, amortize Quill calls in a short adaptive
            // window that grows only when measured backend work is expensive.
            const auto batch_ns = std::clamp<std::uint64_t>(
                minimum_batch_ns + backend_ewma_ns / 2U,
                minimum_batch_ns, maximum_batch_ns);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::nanoseconds(batch_ns);
            while (!first_segment_immediate && events.size() < max_batch_events) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline - now);
                pollfd descriptor{ink_fd, POLLIN, 0};
                const auto ready = ::poll(&descriptor, 1,
                    std::max(1, static_cast<int>((remaining.count() + 999) / 1000)));
                if (ready == 0) break;
                if (ready < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                rm::android::InkEventWire pending{};
                const auto pending_count = ::recv(ink_fd, &pending, sizeof(pending), MSG_DONTWAIT);
                if (pending_count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                if (pending_count == static_cast<ssize_t>(sizeof(pending)) && valid_event(pending)) {
                    observe_event(pending, steady_now_ns());
                    events.push_back(pending);
                    if (pending.kind != rm::android::InkEventKind::segment) break;
                }
            }

            segments.clear();
            bool stroke_boundary = false;
            {
                std::lock_guard lock(ink_overlay_mutex);
                for (const auto& pending : events) {
                    ink_overlay.accept(pending);
                    if (pending.kind == rm::android::InkEventKind::segment)
                        segments.push_back(pending);
                    else
                        stroke_boundary = true;
                }
            }
            if (stroke_boundary) predict = {};
            if (!segments.empty() && predict_horizon_ns > 0 && !stroke_boundary) {
                // Update the velocity window from the real tail of this batch.
                const auto& tail = segments.back();
                const rm::android::Point tail_point{tail.to_x, tail.to_y};
                if (predict.valid && tail.event_time_ns > predict.newest_ns) {
                    predict.previous = predict.newest;
                    predict.previous_ns = predict.newest_ns;
                    predict.newest = tail_point;
                    predict.newest_ns = tail.event_time_ns;
                } else if (!predict.valid) {
                    predict = {true, tail_point, tail_point,
                               tail.event_time_ns, tail.event_time_ns};
                }
                const auto dt_ns = predict.newest_ns - predict.previous_ns;
                const auto dx = static_cast<std::int64_t>(predict.newest.x) -
                                predict.previous.x;
                const auto dy = static_cast<std::int64_t>(predict.newest.y) -
                                predict.previous.y;
                const auto step_sq = dx * dx + dy * dy;
                // Predict only for a genuinely moving pen with sane timing:
                // slow or jittery samples extrapolate noise, and a stroke
                // boundary has no history at all.
                if (dt_ns >= 1'000'000ULL && dt_ns <= 25'000'000ULL &&
                    step_sq >= predict_min_step_px * predict_min_step_px) {
                    auto lead_x = predict.newest.x +
                                  dx * static_cast<std::int64_t>(predict_horizon_ns) /
                                      static_cast<std::int64_t>(dt_ns);
                    auto lead_y = predict.newest.y +
                                  dy * static_cast<std::int64_t>(predict_horizon_ns) /
                                      static_cast<std::int64_t>(dt_ns);
                    const auto lead_dx = lead_x - predict.newest.x;
                    const auto lead_dy = lead_y - predict.newest.y;
                    const auto lead_sq = lead_dx * lead_dx + lead_dy * lead_dy;
                    if (lead_sq > static_cast<std::int64_t>(predict_max_px) * predict_max_px) {
                        // Clamp the lead segment so a fast flick cannot paint a
                        // long speculative spur that outlives the real path.
                        const auto scale = static_cast<double>(predict_max_px) /
                                           std::sqrt(static_cast<double>(lead_sq));
                        lead_x = predict.newest.x +
                                 static_cast<std::int64_t>(lead_dx * scale);
                        lead_y = predict.newest.y +
                                 static_cast<std::int64_t>(lead_dy * scale);
                    }
                    lead_x = std::clamp<std::int64_t>(lead_x, 0, rm::android::kDisplayWidth - 1);
                    lead_y = std::clamp<std::int64_t>(lead_y, 0, rm::android::kDisplayHeight - 1);
                    if (lead_x != predict.newest.x || lead_y != predict.newest.y) {
                        auto lead = tail;
                        lead.from_x = predict.newest.x;
                        lead.from_y = predict.newest.y;
                        lead.to_x = static_cast<std::int32_t>(lead_x);
                        lead.to_y = static_cast<std::int32_t>(lead_y);
                        // Carry the real sample's event time: the synthetic
                        // segment must never extend the stroke's commit window.
                        {
                            std::lock_guard lock(ink_overlay_mutex);
                            ink_overlay.accept(lead);
                        }
                        segments.push_back(lead);
                    }
                }
            }
            if (!segments.empty()) {
                std::string ink_error;
                const auto backend_begin_ns = steady_now_ns();
                if (!backend->ink(
                        segments, ink_error, rm::android::ColorAdjustment{},
                        selected_monochrome_output.load(
                            std::memory_order_acquire)))
                    std::cerr << "ink: " << ink_error << '\n';
                const auto backend_end_ns = steady_now_ns();
                const auto duration_ns = backend_end_ns - backend_begin_ns;
                std::uint64_t newest_event_ns = 0;
                for (const auto& segment : segments)
                    newest_event_ns = std::max(newest_event_ns, segment.event_time_ns);
                const auto dispatch_age_ns = backend_begin_ns >= newest_event_ns
                                                 ? backend_begin_ns - newest_event_ns : 0;
                backend_ewma_ns = backend_ewma_ns == 0
                                      ? duration_ns
                                      : (backend_ewma_ns * 7U + duration_ns) / 8U;
                last_segment_dispatch_ns = stroke_boundary ? 0 : backend_end_ns;
                metrics.record_ink(segments.size(), backend_begin_ns - batch_begin_ns,
                                   duration_ns, dispatch_age_ns, first_segment_immediate);
            }
            synchronize_ink_frame_gate(
                stroke_boundary ? events.back().kind : rm::android::InkEventKind::segment);
        }
    });

    std::thread metrics_thread([&] {
        unsigned writes = 0;
        while (running) {
            metrics.set_backend(backend->stats());
            const auto panel = backend->panel_queue();
            metrics.set_panel_queue(panel.executing, panel.pending, panel.failed,
                                    panel.enqueued, panel.replaced, panel.completed,
                                    panel.canceled,
                                    panel.executing_sequence, panel.pending_sequence,
                                    panel.completed_sequence, panel.last_wait_ns,
                                    panel.maximum_wait_ns, panel.last_execution_ns,
                                    panel.maximum_execution_ns,
                                    panel.interaction_generation,
                                    panel.interaction_active,
                                    panel.executing_terminal,
                                    panel.pending_terminal);
            // Direct-path health is a state owned by the frame server, not a
            // per-frame event, so it is sampled here rather than pushed.
            metrics.set_direct_transport_health(server.health());
            std::string metrics_error;
            if (!metrics.write_json(options.metrics_file, metrics_error))
                std::cerr << "metrics: " << metrics_error << '\n';
            else if (++writes % 30U == 0)
                std::cerr << "performance: refreshed " << options.metrics_file << '\n';
            // A one-second snapshot gives the developer HUD useful feedback
            // without putting metrics serialization on the present path. Keep
            // the journal line at its old ~30 second cadence.
            for (unsigned tick = 0; tick < 4U && running; ++tick)
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    });

    // Every thread, this one included, keeps the signals blocked: they are
    // pending process state now, and the signalfd polled by the frame server
    // is the only place they are consumed. Apply anything that arrived while
    // the workers were starting before publishing readiness or entering the
    // wait. In particular, never tell systemd that a process already asked to
    // stop is ready for a dependent container start.
    int exit_status = 0;
    const auto initial_policy_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (running &&
           !initial_policy_loaded.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < initial_policy_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!initial_policy_loaded.load(std::memory_order_acquire)) {
        std::cerr << "displayd-startup: initial display policy did not load "
                     "within 5 seconds\n";
        exit_status = 1;
        running = false;
    } else {
        log_startup_phase("policy-loaded");
    }
    if (drain_signals()) {
        // This is the ownership boundary consumed by Type=notify and by the
        // GPU gate. Do not publish readiness merely because the process
        // exists: the frame and ink endpoints, their ownership, and every
        // worker must already be usable before Android may proceed.
        std::string notify_error;
        if (!notify_service_manager(
                "READY=1\nSTATUS=Frame and ink brokers ready", notify_error)) {
            std::cerr << notify_error << '\n';
            exit_status = 1;
            running = false;
        } else {
            log_startup_phase("service-ready");
        }
    }

    while (running && (options.max_frames == 0 || received.load() < options.max_frames)) {
        error.clear();
        if (!server.accept_one(error)) {
            // An interrupted wait means the signal descriptor fired: apply
            // whatever arrived before deciding to keep waiting.
            if (error == rm::android::kFrameWaitInterrupted) {
                if (!drain_signals()) break;
                maybe_progress_startup_gate();
                continue;
            }
            if (running) std::cerr << "accept: " << error << '\n';
            continue;
        }
        deferred_present.cancel();
        // A fresh client invalidates the differ's frame; the pending requalify
        // and any not-yet-started panel snapshot would re-present stale pixels,
        // so both go too. An already executing Quill call is non-preemptible;
        // resetting the differ makes the new client's first frame repair it in
        // full immediately afterwards.
        deferred.cancel();
        static_cast<void>(backend->cancel_pending_latest());
        {
            std::lock_guard lock(present_mutex);
            if (motion.cancel()) metrics.record_motion_exit();
            motion_damage.clear();
            motion_session_damage.clear();
            canceled_panel_damage.clear();
            admission_animation_detector.reset();
            animation_exact_probe_pending = false;
            differ.reset();
            ++startup_client_generation;
            if (startup_gate_active) {
                // An exact request is addressed to one negotiated client. If
                // that client exits during a container restart, its response
                // can never arrive; re-arm the request for the new HWC rather
                // than preserving an impossible in-flight state forever.
                startup_exact_repaint_requested = false;
                startup_exact_frame_seen = false;
                startup_exact_frame_seen_ns = 0;
                startup_panel_released = false;
                std::cerr << "displayd-startup-gate: frame client changed; "
                             "exact request re-armed\n";
            }
        }
        while (running && (options.max_frames == 0 || received.load() < options.max_frames)) {
            error.clear();
            std::unique_lock<std::mutex> frame_present_lock;
            PostAckPresent post_ack_present;
            rm::android::MotionDecision motion_decision;
            std::uint32_t frame_content_hints = 0;
            bool request_exact_audit = false;
            bool frame_animation_evidence = false;
            bool frame_animation_probe = false;
            std::uint64_t frame_interaction_generation =
                interaction_generation.load(std::memory_order_acquire);
            std::uint64_t frame_reader_interaction_generation =
                reader_interaction_generation.load(std::memory_order_acquire);
            const bool ok = server.receive_one(
                [&](const rm::android::Present& present) {
                    // Admission runs before FrameServer maps or begins CPU
                    // access to the DMA-BUF, but it shares the motion state
                    // and canceled-damage accumulator with the ink worker.
                    // Keep this short ownership decision serialized with the
                    // presentation path; the lock is released before any
                    // buffer wait, map, copy, or panel operation begins.
                    const auto lock_begin = steady_now_ns();
                    frame_receive_in_flight.store(true, std::memory_order_release);
                    last_frame_activity_ns.store(lock_begin, std::memory_order_release);
                    std::lock_guard admission_lock(present_mutex);
                    const auto now = steady_now_ns();
                    metrics.record_admission_lock_wait(now - lock_begin);
                    if constexpr (rm::android::kRequiresFrozenStandbyBase) {
                        if (standby_frame_parked.load(std::memory_order_acquire)) {
                            // Screen-off buffers are disposable once the final
                            // standby frame owns the glass.  Acknowledge them
                            // without mapping or touching Quill.
                            return rm::android::FrameServer::Admission::acknowledge;
                        }
                    }
                    const bool ready_marker =
                        ::access(motion_ready_file.c_str(), F_OK) == 0;
                    if (!ready_marker) motion_ready_since_ns = 0;
                    else if (motion_ready_since_ns == 0) motion_ready_since_ns = now;
                    const bool runtime_ready = ready_marker &&
                        (motion_ready_grace_ns == 0 ||
                         (now >= motion_ready_since_ns &&
                          now - motion_ready_since_ns >= motion_ready_grace_ns));
                    frame_content_hints = present.content_hints;
                    bool exact_repair =
                        (frame_content_hints & rm::android::hint_exact_repair) != 0;
                    frame_animation_probe = exact_repair &&
                        animation_exact_probe_pending;
                    const bool force_full = refresh_requested.load() ||
                        (present.content_hints & rm::android::hint_force_full) != 0;
                    const bool disqualified =
                        ink_stroke_active.load(std::memory_order_relaxed) ||
                        (present.content_hints & rm::android::hint_ink) != 0 ||
                        !runtime_ready;
                    const auto panel_before_admission = backend->panel_queue();
                    const bool complete_scan_at_admission =
                        rm::android::is_complete_scan_override(
                            policy.override_mode());
                    if (complete_scan_at_admission) {
                        rm::android::DisplayTuning live_tuning;
                        {
                            std::lock_guard tlock(tuning_mutex);
                            live_tuning = tuning;
                        }
                        const auto declared_pixels = (!exact_repair && !force_full &&
                                                      !disqualified)
                            ? rm::android::damage_area(
                                  present.damage,
                                  static_cast<std::int32_t>(
                                      rm::android::kDisplayWidth),
                                  static_cast<std::int32_t>(
                                      rm::android::kDisplayHeight))
                            : 0;
                        const auto animation = admission_animation_detector.observe(
                            live_tuning.animation_detect_enabled, false,
                            declared_pixels, kPanelPixels,
                            live_tuning.animation_area_fraction,
                            present.timestamp_ns,
                            live_tuning.animation_detection_window_ns,
                            std::max(live_tuning.animation_quiet_interval_ns,
                                     full_gpu_animation_quiet_ns));
                        const bool probe_holds_animation =
                            animation_exact_probe_pending && !exact_repair;
                        frame_animation_evidence =
                            (animation.active || probe_holds_animation) &&
                            !exact_repair && !force_full && !disqualified;
                        if (animation.entered && frame_animation_evidence) {
                            std::cerr
                                << "large animation admitted before color #6 coalescer:"
                                << " sequence=" << present.sequence
                                << " declared_pixels=" << declared_pixels << '\n';
                        }
                    } else {
                        admission_animation_detector.reset();
                        animation_exact_probe_pending = false;
                        frame_animation_evidence = false;
                    }
                    {
                        // Every colour mode shares one interaction policy. Color
                        // #6 used to cancel motion outright, which left a drag
                        // with no fast path at all: nothing reached the glass
                        // until the finger stopped, and the whole panel then
                        // cleaned. Its complete frames ride the same session.
                        motion_decision = motion.observe({
                            .host_now_ns = now,
                            .producer_now_ns = present.timestamp_ns,
                            .drag_started_ns = touch_drag_started_ns.load(
                                std::memory_order_acquire),
                            .last_touch_ns = last_touch_ns.load(std::memory_order_relaxed),
                            .frame_sequence = present.sequence,
                            .panel_completed_sequence =
                                panel_before_admission.completed_sequence,
                            .repaint_ack_supported = server.supports_repaint_ack(),
                            .exact_repair = exact_repair,
                            .force_full = force_full,
                            .disqualified = disqualified,
                            .finger_down = touch_finger_down.load(
                                std::memory_order_acquire),
                            .drag_active = touch_drag_active.load(
                                std::memory_order_acquire),
                        });
                    }
                    if (motion_decision.force_exact_repair) {
                        exact_repair = true;
                        frame_content_hints |= rm::android::hint_exact_repair;
                        std::cerr << "motion: bounded tail forced exact repair sequence="
                                  << present.sequence << '\n';
                    }
                    // Tag the frame while admission still owns present_mutex.
                    // The backend compares this value under the same lock used
                    // by begin_interaction(), making stale-frame rejection
                    // independent of thread scheduling after the ACK.
                    frame_interaction_generation =
                        interaction_generation.load(std::memory_order_acquire);
                    frame_reader_interaction_generation =
                        reader_interaction_generation.load(std::memory_order_acquire);

                    if (motion_decision.entered) {
                        const auto drag_started = touch_drag_started_ns.load(
                            std::memory_order_acquire);
                        metrics.record_motion_entry(now >= drag_started
                            ? now - drag_started : 0);
                        metrics.record_motion_touch_entry();
                        motion_damage.clear();
                        motion_session_damage.clear();
                        // A frame queued before the drag is stale by
                        // definition. Cancel it if Quill has not started it;
                        // every canceled region rides on the newest frame.
                        auto canceled = backend->cancel_pending_latest();
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        if (auto pending = deferred.cancel_and_take()) {
                            canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                         pending->damage.begin(),
                                                         pending->damage.end());
                        }
                        auto delayed = deferred_present.cancel_and_take_damage();
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     delayed.begin(), delayed.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        // A canceled terminal color/quality pass represents
                        // requalification debt as well as stale pixels. Keep
                        // the exact same union in the new motion session so
                        // its one terminal tail restores those semantics; the
                        // old code retained only the rectangle for an ordinary
                        // frame and could strand the panel in mono-fast state.
                        motion_damage.insert(motion_damage.end(),
                                             canceled_panel_damage.begin(),
                                             canceled_panel_damage.end());
                        motion_session_damage.insert(
                            motion_session_damage.end(), canceled_panel_damage.begin(),
                            canceled_panel_damage.end());
                        motion_damage = rm::android::normalize_damage(motion_damage);
                        motion_session_damage =
                            rm::android::normalize_damage(motion_session_damage);
                    }
                    if (motion_decision.exited) {
                        metrics.record_motion_exit();
                        if (!motion_decision.quality_settle) {
                            motion_damage.clear();
                            motion_session_damage.clear();
                        }
                    }
                    if (motion_decision.resumed_fling) {
                        // The quiet timer fired during a producer pause, not at
                        // the end of the fling. Cancel the still-cancellable
                        // terminal pass and return every affected pixel to the
                        // continuing session; the next exact tail remains the
                        // one and only quality presentation.
                        auto canceled = backend->cancel_pending_latest();
                        if (auto pending = deferred.cancel_and_take()) {
                            canceled.insert(canceled.end(), pending->damage.begin(),
                                            pending->damage.end());
                        }
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        motion_damage.insert(motion_damage.end(),
                                             canceled.begin(), canceled.end());
                        motion_session_damage.insert(motion_session_damage.end(),
                                                     canceled.begin(), canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        motion_damage = rm::android::normalize_damage(motion_damage);
                        motion_session_damage =
                            rm::android::normalize_damage(motion_session_damage);
                    }
                    if (motion_decision.absorbed_repair)
                        metrics.record_motion_absorbed_repair();

                    const bool motion_frame =
                        motion_decision.action == rm::android::MotionAction::fast ||
                        motion_decision.action == rm::android::MotionAction::drop;
                    if (motion_frame && !exact_repair) {
                        motion_damage.insert(motion_damage.end(), present.damage.begin(),
                                             present.damage.end());
                        motion_session_damage.insert(motion_session_damage.end(),
                                                     present.damage.begin(),
                                                     present.damage.end());
                        motion_damage = rm::android::normalize_damage(motion_damage);
                        motion_session_damage =
                            rm::android::normalize_damage(motion_session_damage);
                    }
                    if (motion_decision.action == rm::android::MotionAction::drop) {
                        metrics.record_motion_skip();
                        if (motion_decision.request_repaint) {
                            metrics.record_motion_repaint_request();
                            return rm::android::FrameServer::Admission::acknowledge_and_repaint;
                        }
                        return rm::android::FrameServer::Admission::acknowledge;
                    }
                    // An exact repair is a whole-panel read and a full compare.
                    // Letting one in mid-drag puts 13.4 MiB of scanning in
                    // front of the finger, and the repair itself would be
                    // discarded by the next scroll frame anyway. Refuse it here,
                    // before any DMA-BUF ownership is taken, and ask the guest
                    // to re-arm: the audit is not lost, only postponed until the
                    // gesture is genuinely over.
                    // Only while a finger is physically on the glass. A motion
                    // session stays "active" through its fling tail, and the
                    // terminal quality repair that ends a scroll is delivered
                    // by a frame which may itself be flagged as an exact
                    // repair - refusing those left the settle decided but
                    // never carried to the panel, so a scroll ended without
                    // its clean-up.
                    if (exact_repair &&
                        (touch_finger_down.load(std::memory_order_acquire) ||
                         touch_drag_active.load(std::memory_order_acquire))) {
                        metrics.record_exact_repair_deferred_for_motion();
                        return rm::android::FrameServer::Admission::acknowledge_and_repaint;
                    }
                    return rm::android::FrameServer::Admission::consume;
                },
                [&](const rm::android::Present& present, std::span<const std::byte> frame,
                    std::string& consume_error) {
                    static_cast<void>(consume_error);
                    // This is the last boundary before a consumed Android
                    // frame can enter the panel owner. If the Power HAL just
                    // published screen-off, freeze the Move shadow first.
                    sync_standby_freeze();
                    frame_present_lock = std::unique_lock<std::mutex>(present_mutex);
                    if constexpr (rm::android::kRequiresFrozenStandbyBase) {
                        // Admission and consumption are separated by DMA-BUF
                        // acquire/map work.  A show request can park the panel
                        // in that interval, so enforce the ownership boundary
                        // again under present_mutex.
                        if (standby_frame_parked.load(std::memory_order_acquire) ||
                            standby_freeze_applied.load(std::memory_order_acquire)) {
                            frame_present_lock.unlock();
                            return true;
                        }
                    }
                    const auto frame_pixel_format = present.pixel_format;
                    const auto frame_source_stride = present.row_stride_bytes;
                    const auto frame_flags = present.flags;
                    const bool complete_scan_frame =
                        rm::android::is_complete_scan_override(
                            policy.override_mode());
                    rm::android::InkOverlay::FrameGate ink_gate;
                    bool commits_ink = false;
                    {
                        std::lock_guard ink_lock(ink_overlay_mutex);
                        // Spatial commit detection probes a rect every few
                        // pixels along every pending stroke and compares both
                        // frames there, holding this mutex while it does. That
                        // is affordable once the writer stops, but it also
                        // fires in the gaps between letters, where it both
                        // blocks the ink thread and grows with everything
                        // written so far - the lag that builds up over a
                        // sentence and bites hardest when starting a word. The
                        // result is only needed to retire the overlay, which
                        // cannot happen until the pen has been idle anyway.
                        const auto last_ink = last_ink_activity_ns.load(
                            std::memory_order_relaxed);
                        const auto probe_now = steady_now_ns();
                        const bool writer_at_rest =
                            ink_settle_ns == 0 || last_ink == 0 ||
                            (probe_now > last_ink && probe_now - last_ink >= ink_settle_ns);
                        if (writer_at_rest && ink_overlay.automatic_frame_commits() &&
                            !ink_overlay.stroke_active() && differ.is_initialized()) {
                            if (ink_overlay.observe_automatic_frame(
                                    frame, frame_source_stride,
                                    differ.last_frame(), rm::android::kDisplayStride,
                                    present.timestamp_ns, probe_now,
                                    rm::android::kDisplayWidth,
                                    rm::android::kDisplayHeight,
                                    frame_pixel_format,
                                    differ.canonical_format().value_or(
                                        rm::android::PixelFormat::xrgb8888))) {
                                metrics.record_ink_automatic_match();
                            }
                        }
                        ink_gate = ink_overlay.gate_frame(
                            present.timestamp_ns, frame_content_hints, steady_now_ns());
                        const auto floor = ink_overlay.committed_frame_floor();
                        commits_ink = floor && present.timestamp_ns >= *floor &&
                            (!ink_overlay.explicit_frame_commits() ||
                             (frame_content_hints & rm::android::hint_stroke_committed) != 0);
                    }
                    // A commit-satisfying frame is still not allowed to repaint
                    // the page while writing is in progress: gate_frame only
                    // knows whether the nib is down right now, so a frame that
                    // lands between two letters would otherwise go straight to
                    // the panel. Require the same idle window the ink thread
                    // uses, and let the presenter's veto re-arm it if the pen
                    // comes back down.
                    if (ink_gate.action ==
                            rm::android::InkOverlay::FrameAction::present &&
                        ink_settle_ns > 0) {
                        std::size_t pending_strokes = 0;
                        {
                            std::lock_guard ink_lock(ink_overlay_mutex);
                            pending_strokes = ink_overlay.pending_strokes();
                        }
                        const auto last_ink = last_ink_activity_ns.load(
                            std::memory_order_relaxed);
                        const auto now_ns = steady_now_ns();
                        const auto idle_ns = now_ns > last_ink ? now_ns - last_ink : 0;
                        if (pending_strokes > 0 && last_ink != 0 &&
                            idle_ns < ink_settle_ns) {
                            ink_gate.action =
                                rm::android::InkOverlay::FrameAction::wait_for_commit;
                            ink_gate.wait_ns = ink_settle_ns - idle_ns;
                        }
                    }
                    if (ink_gate.action !=
                        rm::android::InkOverlay::FrameAction::present) {
                        if (motion.cancel()) metrics.record_motion_exit();
                        motion_damage.clear();
                        motion_session_damage.clear();
                        auto canceled = backend->cancel_pending_latest();
                        canceled_panel_damage.insert(canceled_panel_damage.end(),
                                                     canceled.begin(), canceled.end());
                        canceled_panel_damage =
                            rm::android::normalize_damage(canceled_panel_damage);
                        metrics.record_ink_frame_held(
                            ink_gate.action == rm::android::InkOverlay::FrameAction::hold);
                        if (ink_gate.action == rm::android::InkOverlay::FrameAction::hold) {
                            deferred_present.hold(
                                frame, present.damage, present.sequence,
                                present.timestamp_ns, frame_content_hints,
                                frame_pixel_format, frame_source_stride, frame_flags,
                                present.acquire_wait_ns, present.copy_ns, present_epoch);
                        } else {
                            deferred_present.schedule(
                                frame, present.damage, present.sequence,
                                present.timestamp_ns, frame_content_hints,
                                frame_pixel_format, frame_source_stride, frame_flags,
                                present.acquire_wait_ns, present.copy_ns,
                                ink_gate.wait_ns, present_epoch);
                        }
                        frame_present_lock.unlock();
                        return true; // ack guest; predictive ink owns the panel
                    }
                    const bool force_refresh = refresh_requested.exchange(false);
                    if (commits_ink && motion.cancel()) {
                        metrics.record_motion_exit();
                        motion_damage.clear();
                        motion_session_damage.clear();
                    }
                    const bool motion_fast_frame = !commits_ink &&
                        motion_decision.action == rm::android::MotionAction::fast;
                    const bool motion_quality_settle = motion_decision.quality_settle;
                    // Hold ordinary tap-driven output until the configured
                    // deadline, regardless of whether latest-frame motion is
                    // enabled. This must precede Color clean's shorter burst
                    // coalescer; otherwise its complete GPU frames appear
                    // after the fixed 300-ms quiet period even when the user
                    // selected a longer delay. Empty damage preserves the
                    // complete-scan contract while DeferredPresenter keeps
                    // only the newest snapshot.
                    std::uint64_t update_delay_remaining = 0;
                    {
                        std::lock_guard tlock(tuning_mutex);
                        update_delay_remaining = rm::android::update_delay_remaining_ns(
                            tuning,
                            motion_decision.action ==
                                rm::android::MotionAction::normal,
                            force_refresh, commits_ink,
                            last_touch_ns.load(std::memory_order_relaxed),
                            steady_now_ns());
                    }
                    if (update_delay_remaining > 0) {
                        if (complete_scan_frame) {
                            deferred_present.schedule(
                                frame, std::span<const rm::android::Rect>{},
                                present.sequence, present.timestamp_ns,
                                frame_content_hints, frame_pixel_format,
                                frame_source_stride, frame_flags,
                                present.acquire_wait_ns, present.copy_ns,
                                update_delay_remaining, present_epoch);
                        } else {
                            deferred_present.schedule(
                                frame, present.damage, present.sequence,
                                present.timestamp_ns, frame_content_hints,
                                frame_pixel_format, frame_source_stride,
                                frame_flags, present.acquire_wait_ns,
                                present.copy_ns, update_delay_remaining,
                                present_epoch);
                        }
                        frame_present_lock.unlock();
                        return true; // ack guest; newest frame owns the deadline
                    }
                    // Color #6 receives a complete GPU-composed client target
                    // for every admitted Android transaction, including the
                    // ones an idle producer repeats. Outside an interaction,
                    // keep only the newest snapshot and scan it once the
                    // producer has gone quiet: a burst of loading transactions
                    // then costs one host scan instead of one per buffer. The
                    // deadline is re-armed only by an incoming frame, so it is
                    // not a periodic idle refresh. A drag must never wait on
                    // it, and neither may a manual refresh or an ink hand-off.
                    if (complete_scan_frame && !force_refresh && !commits_ink &&
                        !motion_fast_frame && !motion_quality_settle &&
                        !frame_animation_probe &&
                        !frame_animation_evidence &&
                        motion_decision.action == rm::android::MotionAction::normal) {
                        mode_changed_at_ns.store(0);
                        deferred_present.schedule(
                            frame, std::span<const rm::android::Rect>{},
                            present.sequence, present.timestamp_ns,
                            frame_content_hints, frame_pixel_format,
                            frame_source_stride, frame_flags,
                            present.acquire_wait_ns, present.copy_ns,
                            full_gpu_burst_quiet_ns, present_epoch);
                        frame_present_lock.unlock();
                        return true;
                    }
                    if (motion_decision.request_repaint && !commits_ink) {
                        server.request_repaint_after_ack();
                        metrics.record_motion_repaint_request();
                    }
                    if (motion_fast_frame) metrics.record_motion_fast_frame();
                    // Fresh frame (or forced): it supersedes the held pixels,
                    // but its damage must include all frames we acknowledged
                    // without presenting. Otherwise a pixel changed only in a
                    // skipped intermediate frame can remain stale on glass.
                    auto combined_damage = deferred_present.cancel_and_take_damage();
                    combined_damage.insert(combined_damage.end(),
                                           canceled_panel_damage.begin(),
                                           canceled_panel_damage.end());
                    canceled_panel_damage.clear();
                    if (motion_fast_frame || motion_quality_settle) {
                        combined_damage.insert(combined_damage.end(), motion_damage.begin(),
                                               motion_damage.end());
                        motion_damage.clear();
                    } else {
                        combined_damage.insert(combined_damage.end(), present.damage.begin(),
                                               present.damage.end());
                    }
                    combined_damage = rm::android::normalize_damage(combined_damage);
                    // The exact tail is itself the sole terminal quality job.
                    // Its complete guest buffer repairs TileDiffer, while the
                    // panel update stays bounded to every region rendered fast
                    // during this interaction. There is no delayed second
                    // refresh to collide with the next drag.
                    auto terminal_damage = motion_quality_settle
                        ? rm::android::normalize_damage(motion_session_damage)
                        : std::vector<rm::android::Rect>{};
                    const auto completed_fast_pixels =
                        backend->panel_queue().mono_fast_pixels;
                    const auto settled_ghost_debt =
                        motion_ghost_debt.debt(completed_fast_pixels);
                    const auto terminal_damage_pixels = rm::android::damage_area(
                        terminal_damage,
                        static_cast<std::int32_t>(rm::android::kDisplayWidth),
                        static_cast<std::int32_t>(rm::android::kDisplayHeight));
                    const auto effective_motion_debt_threshold =
                        rm::android::motion_ghost_debt_threshold_for_session(
                            kPanelPixels, terminal_damage_pixels,
                            motion_flash_debt_percent,
                            motion_flash_min_session_percent);
                    const bool motion_ghost_flash =
                        rm::android::motion_ghost_debt_requires_full_refresh(
                            settled_ghost_debt,
                            effective_motion_debt_threshold,
                            motion_quality_settle && !terminal_damage.empty());
                    // Trust for whole-buffer scans comes from the wire, not
                    // from anything the host ORed in afterwards: only a frame
                    // the guest itself flagged was composed with retention off
                    // and holds valid pixels in the retained-bar bands.
                    const bool wire_verified_full =
                        (present.content_hints &
                         (rm::android::hint_exact_repair |
                          rm::android::hint_force_full)) != 0;
                    if (frame_animation_probe)
                        animation_exact_probe_pending = false;
                    const bool prepared = prepare_frame(
                        frame, present.sequence, present.timestamp_ns,
                        frame_content_hints, frame_pixel_format,
                        frame_source_stride, combined_damage, frame_flags,
                        present.acquire_wait_ns, present.copy_ns,
                        false, force_refresh, motion_fast_frame,
                        motion_quality_settle, motion_ghost_flash,
                        frame_animation_evidence, frame_animation_probe,
                        terminal_damage,
                        frame_interaction_generation,
                        frame_reader_interaction_generation,
                        wire_verified_full,
                        request_exact_audit,
                        post_ack_present);
                    if (prepared && request_exact_audit) {
                        // An ink-commit frame is not a reason to abandon the
                        // audit, only to postpone it: asking mid-stroke would
                        // put a full-panel scan in front of the pen. Remember
                        // the debt instead - it outlives this frame, the
                        // mailbox replacing it, and even a reconnect - and let
                        // the refresh worker ask once the pen is up.
                        if (commits_ink ||
                            ink_stroke_active.load(std::memory_order_relaxed))
                            exact_audit_owed = true;
                        else
                            server.request_repaint_after_ack();
                    }
                    if (motion_quality_settle) {
                        metrics.record_motion_quality_settle(
                            settled_ghost_debt, motion_ghost_flash);
                        if (motion_ghost_flash) {
                            // Admission does not pay physical pigment debt.
                            // The owner-thread completion path advances the
                            // baseline only after Quill confirms this full.
                            std::cerr << "motion settle: color-full ghost-debt="
                                      << settled_ghost_debt << " threshold="
                                      << effective_motion_debt_threshold
                                      << " session_pixels="
                                      << terminal_damage_pixels << '\n';
                        }
                        motion_session_damage.clear();
                    }
                    if (!prepared || !post_ack_present) frame_present_lock.unlock();
                    return prepared;
                },
                [&](std::string& post_ack_error) {
                    const bool presented = !post_ack_present ||
                        post_ack_present(post_ack_error);
                    post_ack_present = {};
                    if (frame_present_lock.owns_lock()) frame_present_lock.unlock();
                    return presented;
                // Re-check the asynchronous startup completion promptly even
                // when Home is completely idle. This changes only the host's
                // idle poll, not the guest ACK deadline or refresh policy.
                }, error, startup_gate_active ? 50 : 3000);
            if (frame_receive_in_flight.exchange(false, std::memory_order_acq_rel)) {
                const auto completed_at_ns = steady_now_ns();
                last_frame_activity_ns.store(completed_at_ns, std::memory_order_release);
            }
            // A DMA sync or socket failure can occur after consume but before
            // FrameServer reaches the post-ACK callback. Do not strand the
            // presentation mutex in that rejection path.
            if (frame_present_lock.owns_lock()) frame_present_lock.unlock();
            std::string async_panel_error;
            if (backend->take_async_error(async_panel_error)) {
                std::cerr << "panel queue: " << async_panel_error << '\n';
                exit_status = 1;
                running = false;
                server.close_client();
                break;
            }
            if (!ok) {
                // An idle read is not a disconnect: keep the client and loop so
                // the next present is served on the existing connection.
                if (error == rm::android::kFrameWaitInterrupted) {
                    if (!drain_signals()) break;
                    maybe_progress_startup_gate();
                    continue;
                }
                if (error == rm::android::kFrameReceiveIdle) {
                    maybe_progress_startup_gate();
                    continue;
                }
                if (error != "frame-protocol peer disconnected")
                    std::cerr << "presentation: " << error << '\n';
                server.close_client();
                break;
            }
            maybe_progress_startup_gate();
        }
    }
    running = false;
    snapshot_server.stop();
    ink_activity_changed.notify_all();
    // These callbacks capture backend, differ, policy and present_mutex. Join
    // them explicitly while every captured object and the thread-owned backend
    // are still alive; their destructors remain idempotent safety nets.
    deferred_present.stop();
    deferred.stop();
    ink_thread.join();
    touch_thread.join();
    standby_thread.join();
    refresh_thread.join();
    metrics_thread.join();
    {
        std::lock_guard lock(present_mutex);
        drain_panel_completions();
    }
    // Every worker is joined: this thread is the only one that can present, so
    // the outgoing handoff frame is safe to paint here.
    paint_transition_frame("shutdown");
    {
        std::lock_guard lock(present_mutex);
        drain_panel_completions();
    }
    metrics.set_backend(backend->stats());
    {
        const auto panel = backend->panel_queue();
        metrics.set_panel_queue(panel.executing, panel.pending, panel.failed,
                                panel.enqueued, panel.replaced, panel.completed,
                                panel.canceled, panel.executing_sequence,
                                panel.pending_sequence, panel.completed_sequence,
                                panel.last_wait_ns, panel.maximum_wait_ns,
                                panel.last_execution_ns, panel.maximum_execution_ns,
                                panel.interaction_generation,
                                panel.interaction_active,
                                panel.executing_terminal,
                                panel.pending_terminal);
    }
    std::string final_metrics_error;
    if (!metrics.write_json(options.metrics_file, final_metrics_error))
        std::cerr << "metrics: " << final_metrics_error << '\n';
    // Explicit, because the _exit below skips the server's destructor: the
    // frame socket's filesystem name must be gone before the process is, or
    // the next daemon inherits a stale path.
    server.close();
    ::close(ink_fd);
    ::close(signal_fd);
    ::unlink(options.ink_socket.c_str());
    ::unlink(options.pid_file.c_str());
    // Leave without unwinding. The vendor Quill engine has no shutdown
    // operation and keeps its own threads (EPFramebufferQueue, vsync-flip,
    // framegen) running for the life of the process; destroying the backend
    // and the Qt state underneath them is what produced the SIGSEGV seen on
    // teardown. Everything this daemon owns has already been joined, flushed
    // and unlinked above, so the only work left to skip is destructors that
    // must not run while vendor threads are alive.
    std::cout.flush();
    std::cerr.flush();
    ::_exit(exit_status);
}
