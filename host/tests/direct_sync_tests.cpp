// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
// Deterministic coverage of direct DMA-BUF ownership.
//
// The real ioctl is replaced with an injected implementation so every path can
// be driven on a workstation: a normal START/END pair, an exporter without the
// CPU-access ABI, a failing ioctl, one slow START that passes the soft
// deadline, the follow-on frames deferred while that helper is still stuck,
// the quarantine that withdraws the direct path, and the recovery once the
// helper finally answers.
//
// The C guest client is used rather than the C++ one because only it
// negotiates the repaint-acknowledgement pair the bounded path requires.

#include "rm_android/frame_transport.hpp"

extern "C" {
#include "rm_frame_client.h"
}

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <linux/dma-buf.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::cout << (condition ? "ok   " : "FAIL ") << what << '\n';
    if (!condition) ++failures;
}

// Injected exporter. Counts every START and END so leaks and double releases
// are visible, and can be told to block a chosen number of STARTs.
class FakeExporter {
public:
    void install() {
        rm::android::set_dma_sync_function_for_testing(
            [this](int, std::uint64_t flags, bool& supported, std::string& error) {
                return sync(flags, supported, error);
            });
    }
    static void uninstall() { rm::android::set_dma_sync_function_for_testing({}); }

    void set_supported(bool value) { supported_ = value; }
    void set_failing(bool value) { failing_ = value; }
    // The next `count` STARTs block until release_blocked() is called.
    void block_next_starts(unsigned count) {
        std::lock_guard lock(mutex_);
        blocking_starts_ = count;
    }
    void release_blocked() {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        changed_.notify_all();
    }
    void wait_until_balanced() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] {
            return starts_in_flight_ == 0 && ends_.load() >= starts_.load();
        });
    }

    [[nodiscard]] std::uint64_t starts() const { return starts_.load(); }
    [[nodiscard]] std::uint64_t ends() const { return ends_.load(); }

private:
    bool sync(std::uint64_t flags, bool& supported, std::string& error) {
        supported = supported_;
        if (!supported_) return true;
        if (failing_) {
            error = "injected DMA-BUF synchronization failure";
            return false;
        }
        if ((flags & DMA_BUF_SYNC_END) != 0) {
            {
                // Use the same lock as wait_until_balanced() so an END cannot
                // land between its predicate check and the condition wait.
                std::lock_guard lock(mutex_);
                ends_.fetch_add(1);
            }
            changed_.notify_all();
            return true;
        }
        starts_.fetch_add(1);
        std::unique_lock lock(mutex_);
        if (blocking_starts_ > 0) {
            --blocking_starts_;
            ++starts_in_flight_;
            changed_.wait(lock, [&] { return released_; });
            --starts_in_flight_;
            changed_.notify_all();
        }
        return true;
    }

    std::atomic<std::uint64_t> starts_{};
    std::atomic<std::uint64_t> ends_{};
    std::mutex mutex_;
    std::condition_variable changed_;
    unsigned blocking_starts_{};
    unsigned starts_in_flight_{};
    bool released_{};
    bool supported_{true};
    bool failing_{};
};

// One guest connection plus a scratch DMA-BUF stand-in, so a scenario is a few
// lines rather than a page of setup.
class Harness {
public:
    explicit Harness(const std::string& name)
        : socket_((std::filesystem::temp_directory_path() /
                   (name + "-" + std::to_string(::getpid()) + ".sock")).string()),
          frame_path_((std::filesystem::temp_directory_path() /
                       (name + "-frame-" + std::to_string(::getpid()))).string()) {
        std::string error;
        listening_ = server_.listen_at(socket_, error);
        frame_fd_ = ::open(frame_path_.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        if (frame_fd_ >= 0 &&
            ::ftruncate(frame_fd_, static_cast<off_t>(bytes())) == 0) {
            auto* mapping = static_cast<std::byte*>(
                ::mmap(nullptr, bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, frame_fd_, 0));
            if (mapping != MAP_FAILED) {
                std::fill(mapping, mapping + bytes(), std::byte{0x21});
                ::munmap(mapping, bytes());
            }
        }
    }

    ~Harness() {
        if (client_ != nullptr) rm_frame_client_close(client_);
        if (frame_fd_ >= 0) ::close(frame_fd_);
        ::unlink(frame_path_.c_str());
        server_.close();
    }

    [[nodiscard]] bool ready() const { return listening_ && frame_fd_ >= 0; }
    [[nodiscard]] static std::size_t bytes() {
        return static_cast<std::size_t>(rm::android::kDisplayStride) *
               rm::android::kDisplayHeight;
    }
    rm::android::FrameServer& server() { return server_; }

    // Connects a guest. Returns whether the direct capability survived the
    // handshake, which is how a quarantine becomes visible to the client.
    bool connect() {
        if (client_ != nullptr) {
            rm_frame_client_close(client_);
            client_ = nullptr;
        }
        std::string accept_error;
        std::thread accept_thread([&] { server_.accept_one(accept_error); });
        char error[160] = {0};
        client_ = rm_frame_client_open(socket_.c_str(), 0, error, sizeof(error));
        accept_thread.join();
        return client_ != nullptr && accept_error.empty();
    }

    [[nodiscard]] const std::string& socket_path() const { return socket_; }

    [[nodiscard]] bool poll_exact_repaint() {
        return client_ != nullptr &&
               rm_frame_client_poll_exact_repaint(client_) != 0;
    }

    [[nodiscard]] bool take_exact_repaint() {
        return client_ != nullptr &&
               rm_frame_client_take_exact_repaint(client_) != 0;
    }

    [[nodiscard]] bool client_has_direct() const {
        return client_ != nullptr && rm_frame_client_supports_direct_fd(client_) != 0;
    }

    // Sends one direct frame and services it. Returns the server's verdict.
    struct Outcome {
        bool server_ok{};
        bool consumed{};
        int client_result{};
        std::string error;
    };

    Outcome present_direct(std::uint64_t sequence) {
        Outcome outcome;
        std::thread server_thread([&] {
            outcome.server_ok = server_.receive_one(
                [&](const rm::android::Present&, std::span<const std::byte>,
                    std::string&) {
                    outcome.consumed = true;
                    return true;
                },
                outcome.error);
        });
        const rm_frame_rect damage{0, 0, 32, 32};
        char error[160] = {0};
        outcome.client_result = rm_frame_client_present_direct(
            client_, sequence, 1000 + sequence, frame_fd_, rm::android::kDisplayStride, 0,
            RM_FRAME_HINT_TEXT, &damage, 1, 0, error, sizeof(error));
        server_thread.join();
        return outcome;
    }

private:
    std::string socket_;
    std::string frame_path_;
    rm::android::FrameServer server_;
    rm_frame_client* client_{nullptr};
    int frame_fd_{-1};
    bool listening_{};
};

} // namespace

int main() {
    // A healthy exporter: every consumed frame pairs exactly one START with
    // one END, and nothing is deferred.
    {
        FakeExporter exporter;
        exporter.install();
        Harness harness("rm-direct-sync-normal");
        if (!harness.ready() || !harness.connect()) {
            std::cerr << "could not establish the normal-path harness\n";
            return 1;
        }
        const auto first = harness.present_direct(1);
        const auto second = harness.present_direct(2);
        check(first.server_ok && first.consumed && second.server_ok && second.consumed,
              "a responsive exporter delivers pixels for every direct frame");
        check(exporter.starts() == 2 && exporter.ends() == 2,
              "each consumed direct frame pairs one START with one END");
        const auto health = harness.server().health();
        check(health.dma_sync_timeouts == 0 && health.cleanup_in_flight_deferrals == 0 &&
                  health.direct_quarantines == 0,
              "a healthy exporter reports no ownership incidents");
        FakeExporter::uninstall();
    }

    // An exporter without the CPU-access ABI must still deliver pixels; the
    // legacy import path covers cache maintenance and no END is owed.
    {
        FakeExporter exporter;
        exporter.set_supported(false);
        exporter.install();
        Harness harness("rm-direct-sync-unsupported");
        if (!harness.ready() || !harness.connect()) {
            std::cerr << "could not establish the unsupported-exporter harness\n";
            return 1;
        }
        const auto outcome = harness.present_direct(1);
        check(outcome.server_ok && outcome.consumed,
              "an exporter without DMA-BUF CPU access still delivers pixels");
        check(exporter.ends() == 0, "no END is issued when START was never supported");
        FakeExporter::uninstall();
    }

    // A failing ioctl is a hard error: no pixels, and no END owed for a START
    // that never took effect.
    {
        FakeExporter exporter;
        exporter.set_failing(true);
        exporter.install();
        Harness harness("rm-direct-sync-failure");
        if (!harness.ready() || !harness.connect()) {
            std::cerr << "could not establish the failing-exporter harness\n";
            return 1;
        }
        const auto outcome = harness.present_direct(1);
        check(!outcome.server_ok && !outcome.consumed,
              "a failing cache-maintenance ioctl rejects the frame");
        check(exporter.ends() == 0, "a failed START does not leave an END owed");
        FakeExporter::uninstall();
    }

    // The headline case: one START that never returns. The frame is
    // acknowledged without pixels, the follow-on frames are deferred while the
    // helper is stuck, the direct path is withdrawn, and the abandoned START
    // is balanced once the exporter finally answers.
    {
        FakeExporter exporter;
        exporter.block_next_starts(1);
        exporter.install();
        Harness harness("rm-direct-sync-stuck");
        if (!harness.ready() || !harness.connect()) {
            std::cerr << "could not establish the stuck-exporter harness\n";
            return 1;
        }
        const auto stalled = harness.present_direct(1);
        check(stalled.server_ok && !stalled.consumed,
              "a START past its deadline acknowledges the frame without reading it");
        check(stalled.client_result == RM_FRAME_PRESENT_REPAINT_REQUESTED,
              "a deferred frame asks the guest for an exact replacement");
        check(harness.server().health().dma_sync_timeouts == 1,
              "the soft deadline is counted as a timeout, not as a busy helper");

        bool quarantined = false;
        unsigned deferrals = 0;
        for (unsigned attempt = 0; attempt < 16 && !quarantined; ++attempt) {
            const auto outcome = harness.present_direct(2 + attempt);
            if (outcome.consumed) break;
            if (outcome.server_ok) ++deferrals;
            else quarantined = true;
        }
        const auto health = harness.server().health();
        check(quarantined && health.direct_quarantines == 1,
              "a helper that stays stuck withdraws the direct path");
        // The frame that trips the quarantine was itself deferred behind the
        // stuck helper, so it is counted too even though it was not
        // acknowledged.
        check(deferrals > 0 && health.cleanup_in_flight_deferrals == deferrals + 1,
              "frames deferred behind a stuck helper are counted separately");
        check(health.direct_quarantined, "the quarantine is visible while it holds");

        // The guest reconnects and must be offered staging, not the same
        // zero-copy path that just wedged.
        check(harness.connect() && !harness.client_has_direct(),
              "a reconnect during quarantine negotiates staging transfers");

        exporter.release_blocked();
        exporter.wait_until_balanced();
        check(exporter.ends() >= 1, "the abandoned START is balanced by its helper");

        // Only once the helper is genuinely finished may direct return.
        bool recovered = false;
        for (unsigned attempt = 0; attempt < 50 && !recovered; ++attempt) {
            if (harness.connect() && harness.client_has_direct()) recovered = true;
            else std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(recovered && harness.server().health().direct_recoveries >= 1,
              "direct transfers return after the stuck helper completes");
        if (recovered) {
            const auto outcome = harness.present_direct(99);
            check(outcome.server_ok && outcome.consumed,
                  "the recovered direct path delivers pixels again");
        }
        FakeExporter::uninstall();
    }

    // The host can ask an idle guest for one complete frame. This is what lets
    // a cleanup repair an unverified canonical image without waiting for an
    // unrelated application to draw.
    {
        Harness harness("rm-direct-push");
        if (!harness.ready() || !harness.connect()) {
            std::cerr << "could not establish the repaint-push harness\n";
            return 1;
        }
        check(harness.server().supports_repaint_push(),
              "a current guest negotiates unsolicited repaint requests");
        std::string push_error;
        check(harness.server().push_exact_repaint(push_error) && push_error.empty(),
              "the host can request an exact frame outside a present");
        check(harness.poll_exact_repaint(),
              "an idle guest observes the request without presenting");
        check(!harness.poll_exact_repaint(),
              "one request is delivered exactly once");

        // A request that races a present must not corrupt that present's
        // acknowledgement: same size, distinct status, read in the same loop.
        std::string racing_error;
        check(harness.server().push_exact_repaint(racing_error),
              "a second request can be queued while the guest is busy");
        const auto outcome = harness.present_direct(7);
        check(outcome.server_ok && outcome.consumed,
              "a queued request does not disturb the next presentation");
        check(harness.take_exact_repaint(),
              "the racing request is still delivered to the guest");
    }

    // A guest that predates the capability must never be sent one.
    {
        Harness harness("rm-direct-push-legacy");
        if (!harness.ready()) {
            std::cerr << "could not establish the legacy-client harness\n";
            return 1;
        }
        std::string accept_error;
        std::thread accept_thread([&] { harness.server().accept_one(accept_error); });
        rm::android::FrameClient legacy;
        std::string connect_error;
        const bool connected = legacy.connect_to(
            harness.socket_path(), rm::android::PixelFormat::xrgb8888, connect_error);
        accept_thread.join();
        check(connected && accept_error.empty(),
              "a client without the newer capabilities still connects");
        check(!harness.server().supports_repaint_push(),
              "no unsolicited requests are negotiated with an older client");
        std::string push_error;
        check(harness.server().push_exact_repaint(push_error) && push_error.empty(),
              "requesting a repaint from an older client is a silent no-op");
        check(!legacy.disconnected(),
              "the older client's connection is undisturbed");
    }

    if (failures != 0) {
        std::cerr << failures << " direct DMA-BUF ownership checks failed\n";
        return 1;
    }
    std::cout << "direct DMA-BUF ownership tests passed\n";
    return 0;
}
