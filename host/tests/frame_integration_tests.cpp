// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_transport.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <pthread.h>
#include <string>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>

namespace {

void record_interrupt(int) {}

bool wait_until(const std::atomic_bool& done, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return done.load();
}

bool install_interrupt_handler(struct sigaction& previous) {
    struct sigaction action {};
    action.sa_handler = record_interrupt;
    ::sigemptyset(&action.sa_mask);
    // Match displayd: the wait must return EINTR instead of being restarted.
    return ::sigaction(SIGTERM, &action, &previous) == 0;
}

bool clientless_accept_is_interruptible() {
    using namespace rm::android;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-interrupt-accept-" +
                          std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string setup_error;
    if (!server.listen_at(socket, setup_error)) {
        std::cerr << setup_error << '\n';
        return false;
    }
    struct sigaction previous {};
    if (!install_interrupt_handler(previous)) {
        std::cerr << "cannot install frame wait test handler\n";
        return false;
    }

    std::atomic_bool entered{false};
    std::atomic_bool done{false};
    bool accepted = true;
    std::string wait_error;
    std::thread waiter([&] {
        entered = true;
        accepted = server.accept_one(wait_error);
        done = true;
    });
    if (!wait_until(entered, std::chrono::seconds(1))) {
        std::cerr << "accept interrupt test did not start\n";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    const bool signal_sent = ::pthread_kill(waiter.native_handle(), SIGTERM) == 0;
    const bool prompt = signal_sent && wait_until(done, std::chrono::seconds(1));
    if (!prompt) {
        // Always recover the test thread. A connection wakes either a regressed
        // blocking accept or the poll wait so ctest itself cannot hang.
        FrameClient rescue;
        std::string rescue_error;
        static_cast<void>(rescue.connect_to(socket, PixelFormat::xrgb8888, rescue_error));
        rescue.close();
    }
    waiter.join();
    ::sigaction(SIGTERM, &previous, nullptr);
    if (!prompt || accepted || wait_error != kFrameWaitInterrupted) {
        std::cerr << "clientless accept did not report a prompt signal interruption: "
                  << wait_error << '\n';
        return false;
    }
    return true;
}

bool connected_receive_is_interruptible() {
    using namespace rm::android;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-interrupt-receive-" +
                          std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string setup_error;
    if (!server.listen_at(socket, setup_error)) {
        std::cerr << setup_error << '\n';
        return false;
    }
    struct sigaction previous {};
    if (!install_interrupt_handler(previous)) {
        std::cerr << "cannot install frame wait test handler\n";
        return false;
    }

    std::atomic_bool receiving{false};
    std::atomic_bool done{false};
    bool received = true;
    std::string wait_error;
    std::thread waiter([&] {
        if (!server.accept_one(wait_error)) {
            done = true;
            return;
        }
        receiving = true;
        received = server.receive_one(
            [](const Present&, std::span<const std::byte>, std::string&) { return true; },
            wait_error);
        done = true;
    });
    FrameClient client;
    std::string client_error;
    if (!client.connect_to(socket, PixelFormat::xrgb8888, client_error) ||
        !wait_until(receiving, std::chrono::seconds(1))) {
        std::cerr << "receive interrupt test could not connect: " << client_error << '\n';
        client.close();
        waiter.join();
        ::sigaction(SIGTERM, &previous, nullptr);
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    const bool signal_sent = ::pthread_kill(waiter.native_handle(), SIGTERM) == 0;
    const bool prompt = signal_sent && wait_until(done, std::chrono::seconds(1));
    if (!prompt) {
        auto buffer = client.buffer(0);
        std::fill(buffer.begin(), buffer.end(), std::byte{0});
        Present rescue;
        rescue.sequence = 1;
        rescue.pixel_format = PixelFormat::xrgb8888;
        rescue.damage = {{0, 0, 1, 1}};
        static_cast<void>(client.present(rescue, client_error));
    }
    waiter.join();
    client.close();
    ::sigaction(SIGTERM, &previous, nullptr);
    if (!prompt || received || wait_error != kFrameWaitInterrupted) {
        std::cerr << "connected receive did not report a prompt signal interruption: "
                  << wait_error << '\n';
        return false;
    }
    return true;
}

bool undersized_direct_frame_is_rejected() {
    using namespace rm::android;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-small-direct-" +
                          std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string server_error;
    if (!server.listen_at(socket, server_error)) {
        std::cerr << server_error << '\n';
        return false;
    }
    bool callback_called = false;
    bool server_received = true;
    std::thread server_thread([&] {
        if (server.accept_one(server_error)) {
            server_received = server.receive_one(
                [&](const Present&, std::span<const std::byte>, std::string&) {
                    callback_called = true;
                    return true;
                }, server_error);
        }
        // A malformed frame terminates the protocol connection in displayd;
        // mirror that ownership here so the waiting client gets EOF promptly.
        server.close_client();
    });

    FrameClient client;
    std::string client_error;
    if (!client.connect_to(socket, PixelFormat::xrgb8888, client_error)) {
        std::cerr << client_error << '\n';
        server_thread.join();
        return false;
    }
    const auto direct_path = std::filesystem::temp_directory_path() /
                             ("rm-small-direct-" + std::to_string(::getpid()));
    const int direct_fd = ::open(direct_path.c_str(),
                                 O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    std::filesystem::remove(direct_path);
    if (direct_fd < 0 || ::ftruncate(direct_fd, 4096) < 0) {
        std::cerr << "cannot create undersized direct allocation\n";
        if (direct_fd >= 0) ::close(direct_fd);
        client.close();
        server_thread.join();
        return false;
    }
    Present present;
    present.sequence = 1;
    present.pixel_format = PixelFormat::rgba8888;
    present.row_stride_bytes = kDisplayStride + 48U;
    present.damage = {{0, 0, 1, 1}};
    const bool client_accepted = client.present_fd(present, direct_fd, client_error);
    ::close(direct_fd);
    client.close();
    server_thread.join();
    if (client_accepted || server_received || callback_called ||
        server_error != "direct frame descriptor is too small") {
        std::cerr << "undersized direct frame was not rejected safely: "
                  << server_error << '\n';
        return false;
    }
    return true;
}

bool direct_ack_precedes_post_work() {
    using namespace rm::android;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-post-ack-" +
                          std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string server_error;
    if (!server.listen_at(socket, server_error)) {
        std::cerr << server_error << '\n';
        return false;
    }
    FrameReceiveTimings observed{};
    std::atomic_bool timing_seen{false};
    server.set_timing_observer([&](const FrameReceiveTimings& timings) {
        observed = timings;
        timing_seen = true;
    });
    std::atomic_bool post_entered{false};
    std::atomic_bool release_post{false};
    bool server_received = false;
    std::thread server_thread([&] {
        if (!server.accept_one(server_error)) return;
        server_received = server.receive_one(
            [](const Present&, std::span<const std::byte> pixels, std::string& error) {
                if (pixels.empty() || pixels.front() != std::byte{0x36}) {
                    error = "post-ack test received incorrect direct pixels";
                    return false;
                }
                return true;
            },
            [&](std::string&) {
                post_entered = true;
                while (!release_post.load())
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return true;
            }, server_error);
    });

    FrameClient client;
    std::string client_error;
    if (!client.connect_to(socket, PixelFormat::xrgb8888, client_error)) {
        std::cerr << client_error << '\n';
        release_post = true;
        server_thread.join();
        return false;
    }
    const auto direct_path = std::filesystem::temp_directory_path() /
                             ("rm-post-ack-direct-" + std::to_string(::getpid()));
    const int direct_fd = ::open(direct_path.c_str(),
                                 O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    std::filesystem::remove(direct_path);
    const auto frame_bytes = static_cast<std::size_t>(kDisplayStride) * kDisplayHeight;
    if (direct_fd < 0 || ::ftruncate(direct_fd, static_cast<off_t>(frame_bytes)) < 0) {
        std::cerr << "cannot create post-ack direct allocation\n";
        if (direct_fd >= 0) ::close(direct_fd);
        client.close();
        release_post = true;
        server_thread.join();
        return false;
    }
    void* mapping = ::mmap(nullptr, frame_bytes, PROT_READ | PROT_WRITE,
                           MAP_SHARED, direct_fd, 0);
    if (mapping == MAP_FAILED) {
        std::cerr << "cannot map post-ack direct allocation\n";
        ::close(direct_fd);
        client.close();
        release_post = true;
        server_thread.join();
        return false;
    }
    std::memset(mapping, 0x36, frame_bytes);
    Present present;
    present.sequence = 1;
    present.pixel_format = PixelFormat::xrgb8888;
    present.damage = {{0, 0, 1, 1}};
    std::atomic_bool client_done{false};
    bool client_presented = false;
    std::thread client_thread([&] {
        client_presented = client.present_fd(present, direct_fd, client_error);
        client_done = true;
    });
    const bool reached_post = wait_until(post_entered, std::chrono::seconds(1));
    const bool acked_while_post_blocked =
        reached_post && wait_until(client_done, std::chrono::seconds(1));
    // Keep a measurable post-ACK interval for the telemetry assertion.
    if (acked_while_post_blocked)
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    release_post = true;
    client_thread.join();
    server_thread.join();
    client.close();
    ::munmap(mapping, frame_bytes);
    ::close(direct_fd);
    if (!acked_while_post_blocked || !client_presented || !server_received ||
        !timing_seen.load() || !observed.direct || observed.packet_to_ack_ns == 0 ||
        observed.post_ack_ns < 20'000'000ULL) {
        std::cerr << "direct acknowledgement did not precede post work: "
                  << server_error << ' ' << client_error << '\n';
        return false;
    }
    return true;
}

bool metadata_admission_drops_before_direct_access() {
    using namespace rm::android;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-metadata-drop-" +
                          std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string server_error;
    if (!server.listen_at(socket, server_error)) {
        std::cerr << server_error << '\n';
        return false;
    }
    FrameReceiveTimings observed{};
    bool timing_seen = false;
    bool consume_called = false;
    server.set_timing_observer([&](const FrameReceiveTimings& timings) {
        observed = timings;
        timing_seen = true;
    });
    bool server_received = false;
    std::thread server_thread([&] {
        if (!server.accept_one(server_error)) return;
        server_received = server.receive_one(
            [](const Present&) { return FrameServer::Admission::acknowledge; },
            [&](const Present&, std::span<const std::byte>, std::string&) {
                consume_called = true;
                return true;
            }, {}, server_error);
    });

    FrameClient client;
    std::string client_error;
    if (!client.connect_to(socket, PixelFormat::xrgb8888, client_error)) {
        std::cerr << client_error << '\n';
        server_thread.join();
        return false;
    }
    const auto direct_path = std::filesystem::temp_directory_path() /
                             ("rm-metadata-drop-direct-" +
                              std::to_string(::getpid()));
    const int direct_fd = ::open(direct_path.c_str(),
                                 O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    std::filesystem::remove(direct_path);
    const auto frame_bytes = static_cast<std::size_t>(kDisplayStride) * kDisplayHeight;
    if (direct_fd < 0 || ::ftruncate(direct_fd, static_cast<off_t>(frame_bytes)) < 0) {
        if (direct_fd >= 0) ::close(direct_fd);
        client.close();
        server_thread.join();
        return false;
    }
    Present present;
    present.sequence = 1;
    present.pixel_format = PixelFormat::xrgb8888;
    present.damage = {{0, 0, 128, 128}};
    const bool accepted = client.present_fd(present, direct_fd, client_error);
    ::close(direct_fd);
    client.close();
    server_thread.join();
    if (!accepted || !server_received || consume_called || !timing_seen ||
        !observed.direct || !observed.metadata_dropped ||
        observed.dma_sync_start_ns != 0 || observed.mapping_ns != 0 ||
        observed.cpu_prep_ns != 0 || observed.consume_ns != 0 ||
        observed.dma_sync_end_ns != 0) {
        std::cerr << "metadata admission touched a discarded DMA-BUF: "
                  << server_error << ' ' << client_error << '\n';
        return false;
    }
    return true;
}

} // namespace

int main() {
    using namespace rm::android;
    constexpr std::uint32_t direct_stride = kDisplayStride + 48U;
    const auto socket = (std::filesystem::temp_directory_path() /
                         ("rm-frame-" + std::to_string(::getpid()) + ".sock")).string();
    FrameServer server;
    std::string error;
    if (!server.listen_at(socket, error)) { std::cerr << error << '\n'; return 1; }

    bool callback_called = false;
    std::string server_error;
    unsigned callback_count = 0;
    std::thread server_thread([&] {
        if (!server.accept_one(server_error)) return;
        for (unsigned expected = 0; expected < 2; ++expected) {
            if (!server.receive_one(
                    [&](const Present& present, std::span<const std::byte> pixels,
                        std::string& callback_error) {
                        if (server.supports_repaint_ack()) {
                            callback_error =
                                "generic C++ client unexpectedly negotiated repaint ACKs";
                            return false;
                        }
                        // A request against an old/non-capable client is a
                        // safe no-op and its client still receives status 0.
                        server.request_repaint_after_ack();
                        const bool direct = expected == 1;
                        const auto expected_stride = direct ? direct_stride : kDisplayStride;
                        if (present.sequence != 7 + expected || present.buffer_index != 0 ||
                            present.damage != std::vector<Rect>{{10, 20, 30, 40}} ||
                            present.pixel_format != (direct ? PixelFormat::rgba8888
                                                           : PixelFormat::xrgb8888) ||
                            ((present.flags & present_flag_direct_fd) != 0) != direct ||
                            present.row_stride_bytes != expected_stride ||
                            pixels.size() != static_cast<std::size_t>(expected_stride) *
                                                 kDisplayHeight ||
                            pixels.front() != (direct ? std::byte{0x6b} : std::byte{0x5a}) ||
                            (direct &&
                             (pixels[kDisplayStride] != std::byte{0x7d} ||
                              pixels[direct_stride] != std::byte{0x6b}))) {
                            callback_error = "callback received incorrect frame data";
                            return false;
                        }
                        ++callback_count;
                        callback_called = true;
                        return true;
                    }, server_error)) return;
        }
    });

    FrameClient client;
    if (!client.connect_to(socket, PixelFormat::xrgb8888, error)) {
        std::cerr << error << '\n'; server_thread.join(); return 1;
    }
    auto buffer = client.buffer(0);
    std::fill(buffer.begin(), buffer.end(), std::byte{0x5a});
    Present present;
    present.sequence = 7;
    present.timestamp_ns = 123456;
    present.buffer_index = 0;
    present.content_hints = hint_text;
    present.damage = {{10, 20, 30, 40}};
    if (!client.present(present, error)) {
        std::cerr << error << '\n'; client.close(); server_thread.join(); return 1;
    }
    const auto direct_path = std::filesystem::temp_directory_path() /
                             ("rm-direct-frame-" + std::to_string(::getpid()));
    const int direct_fd = ::open(direct_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    std::filesystem::remove(direct_path);
    const auto frame_bytes = static_cast<std::size_t>(direct_stride) * kDisplayHeight;
    if (direct_fd < 0 || ::ftruncate(direct_fd, static_cast<off_t>(frame_bytes)) < 0) {
        std::cerr << "cannot create direct frame allocation\n";
        if (direct_fd >= 0) ::close(direct_fd);
        client.close(); server_thread.join(); return 1;
    }
    void* direct_map = ::mmap(nullptr, frame_bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                              direct_fd, 0);
    if (direct_map == MAP_FAILED) {
        std::cerr << "cannot map direct frame allocation\n";
        ::close(direct_fd); client.close(); server_thread.join(); return 1;
    }
    std::memset(direct_map, 0x7d, frame_bytes);
    for (std::uint32_t y = 0; y < kDisplayHeight; ++y)
        std::memset(static_cast<std::byte*>(direct_map) +
                        static_cast<std::size_t>(y) * direct_stride,
                    0x6b, kDisplayStride);
    present.sequence = 8;
    present.pixel_format = PixelFormat::rgba8888;
    present.row_stride_bytes = direct_stride;
    present.acquire_wait_ns = 321;
    if (!client.supports_direct_fd() || !client.present_fd(present, direct_fd, error)) {
        std::cerr << error << '\n';
        ::munmap(direct_map, frame_bytes); ::close(direct_fd);
        client.close(); server_thread.join(); return 1;
    }
    ::munmap(direct_map, frame_bytes);
    ::close(direct_fd);
    server_thread.join();
    client.close();
    if (!server_error.empty()) { std::cerr << server_error << '\n'; return 1; }
    if (!callback_called || callback_count != 2) {
        std::cerr << "frame callbacks were not called\n"; return 1;
    }
    if (!clientless_accept_is_interruptible() || !connected_receive_is_interruptible() ||
        !undersized_direct_frame_is_rejected() || !direct_ack_precedes_post_work() ||
        !metadata_admission_drops_before_direct_access())
        return 1;
    std::cout << "Frame transport integration test passed\n";
    return 0;
}
