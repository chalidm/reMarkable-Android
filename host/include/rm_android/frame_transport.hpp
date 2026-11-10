// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include "rm_android/frame_protocol.hpp"

#include <atomic>
#include <cstddef>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <sys/types.h>
#include <utility>

namespace rm::android {

// receive_one() reports this when its poll timeout expires with no frame
// pending. The client is healthy and idle; the caller must keep the connection
// open and simply try again.
inline constexpr const char* kFrameReceiveIdle = "frame-protocol receive idle";
// accept_one()/receive_one() report this when a signal interrupts their poll
// wait. The caller must re-check its process run condition before waiting again.
inline constexpr const char* kFrameWaitInterrupted = "frame-protocol wait interrupted";

// Server-side phases for one valid presentation. These deliberately separate
// ownership of the guest allocation (everything through acknowledgement) from
// the panel work that may safely continue afterwards. The guest's HWC IPC
// timer ends at acknowledgement; post_ack_ns is the work that was removed from
// that critical section.
struct FrameReceiveTimings {
    bool direct{};
    bool metadata_dropped{};
    // The direct DMA-BUF still had an unsignalled writer fence after the
    // guest's acquire wait. The server deliberately did not begin CPU access;
    // it acknowledged ownership and requested one quiet exact repaint instead.
    bool fence_deferred{};
    // This frame's own DMA_BUF_IOCTL_SYNC START passed the soft deadline.
    bool dma_sync_timeout{};
    // This frame was deferred without attempting a sync because an earlier
    // abandoned START has not returned yet. Distinguishing the two is what
    // tells a one-off slow fence apart from a genuinely stuck exporter.
    bool cleanup_in_flight{};
    // How long that earlier START has been outstanding, when known.
    std::uint64_t cleanup_age_ns{};
    std::uint64_t dma_sync_start_ns{};
    std::uint64_t mapping_ns{};
    std::uint64_t cpu_prep_ns{};
    std::uint64_t consume_ns{};
    std::uint64_t cpu_fini_ns{};
    std::uint64_t dma_sync_end_ns{};
    std::uint64_t acknowledgement_ns{};
    std::uint64_t packet_to_ack_ns{};
    std::uint64_t post_ack_ns{};
};

// Health of the zero-copy path. displayd publishes these so a stuck exporter
// is visible as a number rather than as an unexplained still panel.
struct DirectTransportHealth {
    // Bounded START calls that passed their soft deadline.
    std::uint64_t dma_sync_timeouts{};
    // Frames deferred because an earlier abandoned START was still running.
    std::uint64_t cleanup_in_flight_deferrals{};
    // Times the direct path was withdrawn and the client forced back to
    // staging through a fresh handshake.
    std::uint64_t direct_quarantines{};
    // Longest observed lifetime of an abandoned START.
    std::uint64_t cleanup_maximum_age_ns{};
    // Handshakes that restored the direct path after a quarantine.
    std::uint64_t direct_recoveries{};
    // Whether the direct path is withheld right now.
    bool direct_quarantined{};
};

// Test seam for the DMA-BUF cache-maintenance ioctl. Production code leaves
// this empty and the real ioctl is used; tests install a callable to drive the
// unsupported, failing, slow and permanently stuck paths deterministically.
using DmaSyncFunction =
    std::function<bool(int fd, std::uint64_t flags, bool& supported, std::string& error)>;
void set_dma_sync_function_for_testing(DmaSyncFunction function);

class FrameClient {
public:
    FrameClient() = default;
    ~FrameClient();
    FrameClient(const FrameClient&) = delete;
    FrameClient& operator=(const FrameClient&) = delete;
    FrameClient(FrameClient&& other) noexcept;
    FrameClient& operator=(FrameClient&& other) noexcept;

    bool connect_to(const std::string& socket_path, PixelFormat format, std::string& error);
    [[nodiscard]] std::span<std::byte> buffer(std::uint32_t index);
    bool present(const Present& present, std::string& error);
    bool present_fd(const Present& present, int frame_fd, std::string& error);
    [[nodiscard]] bool supports_direct_fd() const noexcept {
        return (server_capabilities_ & capability_direct_fd) != 0;
    }
    [[nodiscard]] bool supports_rgb565() const noexcept {
        return (server_capabilities_ & capability_rgb565) != 0;
    }
    [[nodiscard]] bool disconnected() const noexcept;
    void close();

private:
    bool present_packet(const Present& present, int frame_fd, std::string& error);
    int socket_fd_{-1};
    int memory_fd_{-1};
    std::byte* mapping_{nullptr};
    std::size_t bytes_per_buffer_{};
    std::size_t mapping_size_{};
    std::uint64_t last_sequence_{};
    PixelFormat format_{PixelFormat::xrgb8888};
    std::uint32_t server_capabilities_{};
};

class DirectSyncWorker;

class FrameServer {
public:
    enum class Admission {
        consume,
        acknowledge,
        acknowledge_and_repaint,
    };
    using AdmissionCallback = std::function<Admission(const Present&)>;
    using PresentCallback = std::function<bool(const Present&, std::span<const std::byte>, std::string&)>;
    using PostAckCallback = std::function<bool(std::string&)>;
    using TimingObserver = std::function<void(const FrameReceiveTimings&)>;

    FrameServer() = default;
    ~FrameServer();
    FrameServer(const FrameServer&) = delete;
    FrameServer& operator=(const FrameServer&) = delete;

    bool listen_at(const std::string& socket_path, std::string& error);
    // Production displayd admits only the composer service UID (plus real
    // host root in this PID namespace). Tests leave this unset because their
    // in-process client intentionally uses the developer's UID.
    void set_expected_peer_uid(uid_t uid) noexcept { expected_peer_uid_ = uid; }
    // A descriptor polled alongside the socket in every blocking wait. When it
    // becomes readable the wait returns kFrameWaitInterrupted without touching
    // it; the owner drains it and decides what to do. This is how the display
    // daemon shuts down deterministically: signal handlers cannot be trusted
    // (the vendor Quill library replaces them during its initialization), so
    // the signals stay blocked and arrive on a signalfd instead.
    void set_wake_fd(int fd) noexcept { wake_fd_ = fd; }
    // Optional etnaviv render node used as the compatibility fallback for a
    // direct descriptor whose exporter lacks DMA_BUF_IOCTL_SYNC. The current
    // cached client target uses exporter-side cache maintenance, so issuing a
    // second implicit GEM wait after START would race a future BufferQueue
    // writer which is itself waiting on HWC's host-completion fence.
    bool set_direct_render_node(const std::string& path, std::string& error);
    void set_timing_observer(TimingObserver observer) {
        timing_observer_ = std::move(observer);
    }
    bool accept_one(std::string& error);
    bool receive_one(const PresentCallback& callback, std::string& error);
    // consume runs while the guest allocation is owned. After it succeeds the
    // server ends CPU access and sends the acknowledgement, then invokes
    // post_ack. A post-ack failure closes the protocol connection but cannot
    // retroactively reject a buffer the guest is already free to reuse.
    bool receive_one(const PresentCallback& consume, const PostAckCallback& post_ack,
                     std::string& error);
    // The admission callback runs after bounded metadata validation but before
    // DMA_BUF_IOCTL_SYNC, GEM CPU preparation, mmap, or any guest-pixel read.
    // It is the cheap latest-frame discard point used by interaction motion.
    // idle_poll_ms only bounds an empty socket poll. Startup uses a short poll
    // to notice its panel completion; it does not change any I/O/ACK deadline.
    bool receive_one(const AdmissionCallback& admission,
                     const PresentCallback& consume,
                     const PostAckCallback& post_ack,
                     std::string& error, int idle_poll_ms = 3000);
    // Valid only while handling the current receive_one callback. If the
    // client negotiated both repaint and exact-repair capabilities, its
    // successful ACK asks HWC to provide a fresh complete frame after motion
    // becomes quiet without conflating that repair with a full waveform.
    void request_repaint_after_ack() noexcept;
    // Asks the guest for one complete frame without waiting for it to present.
    // Safe to call from a thread other than the frame loop; writes are
    // serialized with acknowledgements. Returns false only on a write failure,
    // and is a no-op when the client did not negotiate the capability.
    bool push_exact_repaint(std::string& error);
    [[nodiscard]] bool supports_repaint_push() const noexcept {
        return (negotiated_capabilities_ & capability_repaint_push) != 0;
    }
    [[nodiscard]] bool supports_repaint_ack() const noexcept {
        constexpr std::uint32_t required =
            capability_repaint_ack | capability_exact_repair;
        return (negotiated_capabilities_ & required) == required;
    }
    void close_client();
    void close();
    void quarantine_direct(std::string& error, std::uint64_t age_ns);
    [[nodiscard]] DirectTransportHealth health() const noexcept {
        return {dma_sync_timeouts_.load(std::memory_order_relaxed),
                cleanup_in_flight_deferrals_.load(std::memory_order_relaxed),
                direct_quarantines_.load(std::memory_order_relaxed),
                cleanup_maximum_age_ns_.load(std::memory_order_relaxed),
                direct_recoveries_.load(std::memory_order_relaxed),
                direct_quarantined_now_.load(std::memory_order_relaxed)};
    }

    [[nodiscard]] const std::string& socket_path() const noexcept { return socket_path_; }

private:
    // A direct present maps the guest's own buffer. SurfaceFlinger cycles a
    // small fixed set of client targets, and mapping 14 MiB per frame costs
    // thousands of page faults before a single pixel is read - measured as a
    // net regression against the staging copy it replaced. Mappings are
    // therefore kept per underlying buffer (device+inode identify it across
    // the fresh fd each SCM_RIGHTS transfer creates) and only recycled when a
    // fourth buffer appears or the client goes away.
    struct DirectMapping {
        unsigned long device{};
        unsigned long inode{};
        void* mapping{nullptr};
        std::size_t mapping_size{};
        std::uint64_t last_used{};
        std::uint32_t drm_handle{};
    };
    DirectMapping* map_direct_frame(int frame_fd, std::size_t mapping_size,
                                    std::string& error);
    bool begin_direct_cpu_access(const DirectMapping& mapping, std::string& error);
    bool end_direct_cpu_access(const DirectMapping& mapping, std::string& error);
    bool open_direct_render_node(std::string& error);
    void release_direct_mapping(DirectMapping& mapping);
    void release_direct_mappings();

    int listen_fd_{-1};
    int client_fd_{-1};
    int memory_fd_{-1};
    int direct_render_fd_{-1};
    std::string direct_render_path_;
    // Not owned: the caller creates, drains and closes it.
    int wake_fd_{-1};
    std::byte* mapping_{nullptr};
    std::size_t bytes_per_buffer_{};
    std::size_t mapping_size_{};
    std::uint64_t last_sequence_{};
    PixelFormat client_format_{PixelFormat::xrgb8888};
    std::uint32_t client_capabilities_{};
    std::uint32_t negotiated_capabilities_{};
    bool repaint_after_ack_{};
    std::string socket_path_;
    std::optional<uid_t> expected_peer_uid_;
    // SurfaceFlinger cycles a small client-target set. Four cached mappings
    // avoid repeated faults without retaining the removed per-layer queues.
    std::array<DirectMapping, 4> direct_mappings_{};
    std::uint64_t direct_mapping_clock_{};
    // One reusable helper owns every bounded DMA_BUF_IOCTL_SYNC START. It is
    // shared so a permanently stuck helper can be orphaned - released by this
    // server and left to finish on its own - without any lifetime tie back to
    // the FrameServer that started it.
    std::shared_ptr<DirectSyncWorker> direct_sync_worker_;
    // A helper abandoned by a quarantine. Held only so the next handshake can
    // tell "the exporter finally answered" from "still stuck"; it is never
    // joined and never used for a frame again.
    std::shared_ptr<DirectSyncWorker> orphaned_sync_worker_;
    // Set when the direct path has been withdrawn after a stuck helper. The
    // handshake masks capability_direct_fd while it is set, which makes the
    // guest fall back to staging copies of the same GPU-rendered framebuffer.
    bool direct_quarantined_{};
    unsigned consecutive_cleanup_deferrals_{};
    // Written by the frame thread, sampled by the metrics thread. Telemetry
    // only: a snapshot may mix adjacent counter values, which never changes a
    // decision.
    std::atomic<std::uint64_t> dma_sync_timeouts_{};
    std::atomic<std::uint64_t> cleanup_in_flight_deferrals_{};
    std::atomic<std::uint64_t> direct_quarantines_{};
    std::atomic<std::uint64_t> cleanup_maximum_age_ns_{};
    std::atomic<std::uint64_t> direct_recoveries_{};
    std::atomic<bool> direct_quarantined_now_{};
    // Acknowledgements are written by the frame loop; an unsolicited repaint
    // push may come from displayd's refresh worker. Both go through this.
    std::mutex client_write_mutex_;
    TimingObserver timing_observer_;
};

} // namespace rm::android
