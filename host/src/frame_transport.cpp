// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/frame_transport.hpp"
#include "rm_android/control_auth.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <iostream>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <drm/drm.h>
#include <drm/etnaviv_drm.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/memfd.h>
#include <memory>
#include <mutex>
#include <numeric>
#include <poll.h>
#include <queue>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace rm::android {
namespace {

std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string errno_message(const char* operation) {
    return std::string(operation) + ": " + std::strerror(errno);
}

bool synchronize_dma_buf(int fd, std::uint64_t flags, bool& supported,
                         std::string& error) {
    dma_buf_sync operation{flags};
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &operation) == 0) {
            supported = true;
            return true;
        }
        if (errno == EINTR || errno == EAGAIN) continue;
        if (errno == ENOTTY) {
            // Integration tests and the software gralloc path use ordinary
            // memfds, which are already CPU coherent and have no sync ioctl.
            supported = false;
            return true;
        }
        error = errno_message("DMA_BUF_IOCTL_SYNC");
        return false;
    }
    error = "DMA_BUF_IOCTL_SYNC remained interrupted";
    return false;
}

// Test seam. Empty in production, in which case the real ioctl above runs.
DmaSyncFunction& dma_sync_function() {
    static DmaSyncFunction function;
    return function;
}

bool invoke_dma_sync(int fd, std::uint64_t flags, bool& supported, std::string& error) {
    if (dma_sync_function()) return dma_sync_function()(fd, flags, supported, error);
    return synchronize_dma_buf(fd, flags, supported, error);
}

} // namespace

void set_dma_sync_function_for_testing(DmaSyncFunction function) {
    dma_sync_function() = std::move(function);
}

// Ownership of one successful DMA_BUF_SYNC START. Every exit from the direct
// path - map failure, GEM preparation failure, a rejected consume callback, a
// disconnect, or success - runs the matching END exactly once, because the
// only way to hold a START is to hold one of these.
class DmaSyncLease {
public:
    DmaSyncLease() = default;
    // Takes ownership of a descriptor referring to the same dma_buf the START
    // was issued on; DMA_BUF_IOCTL_SYNC is per-object, not per-descriptor.
    explicit DmaSyncLease(int owned_fd) noexcept : fd_(owned_fd) {}
    DmaSyncLease(const DmaSyncLease&) = delete;
    DmaSyncLease& operator=(const DmaSyncLease&) = delete;
    DmaSyncLease(DmaSyncLease&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    DmaSyncLease& operator=(DmaSyncLease&& other) noexcept {
        if (this != &other) {
            release(nullptr, nullptr);
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }
    ~DmaSyncLease() { release(nullptr, nullptr); }

    [[nodiscard]] bool held() const noexcept { return fd_ >= 0; }

    // Ends CPU access now. The success path calls this explicitly so the END
    // duration is measured and a failure can be reported; every other path
    // lets the destructor do it and ignores the result.
    bool release(std::uint64_t* duration_ns, std::string* error) {
        if (fd_ < 0) return true;
        const int fd = fd_;
        fd_ = -1;
        const auto begin_ns = steady_now_ns();
        bool supported = true;
        std::string sync_error;
        const bool ok = invoke_dma_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ,
                                        supported, sync_error);
        if (duration_ns != nullptr) *duration_ns = steady_now_ns() - begin_ns;
        if (!ok && error != nullptr) *error = std::move(sync_error);
        ::close(fd);
        return ok;
    }

private:
    int fd_{-1};
};

// Soft deadline for one frame's START. Measured p50 on device is 1.6 ms and
// the observed maximum 3.4 ms, so 50 ms is roughly fifteen times the worst
// normal case: long enough never to fire spuriously, short enough that a
// deferred frame is still fresh.
inline constexpr unsigned kDirectSyncSoftDeadlineMs = 50;
// A helper still inside the ioctl after this long is not going to be released
// by our acknowledgement either. Two seconds is comfortably beyond any real
// fence and well inside the guest's own present deadline.
inline constexpr std::uint64_t kDirectSyncHardDeadlineNs = 2'000'000'000ULL;
// Or this many consecutive frames that never reached their pixels.
inline constexpr unsigned kDirectDeferralQuarantineLimit = 8;

// DMA_BUF_IOCTL_SYNC START is both the required exporter-side cache
// invalidation and an unbounded wait on the reservation object's writer
// fences. A snapshot-before-START check is insufficient: BufferQueue may add
// its next GPU write between those two ioctls, and that write itself waits for
// HWC's host-completion fence. Calling START inline then creates a cycle:
// displayd waits for the future write while the future write waits for
// displayd's ACK.
//
// One reusable helper thread owns the ioctl so the frame path can put a
// deadline on it. On the normal path the helper answers in 1-3 ms and is
// reused by the next frame. On timeout the caller acknowledges without reading
// and requests an exact repaint; the ACK releases the helper, which balances
// its abandoned START with END and becomes available again. A helper that
// never returns is orphaned rather than joined, and the direct path is
// withdrawn until it finishes.
class DirectSyncWorker {
public:
    enum class Result {
        started,      // START completed; the caller now owns a lease.
        unsupported,  // The exporter has no CPU-access ABI; use the legacy path.
        timed_out,    // This frame's START passed the soft deadline.
        busy,         // An earlier abandoned START has not returned yet.
        failed,       // The ioctl reported an error.
    };

    static std::shared_ptr<DirectSyncWorker> create() {
        auto worker = std::make_shared<DirectSyncWorker>(PrivateTag{});
        worker->thread_ = std::thread([worker] { worker->run(); });
        return worker;
    }

    struct PrivateTag { explicit PrivateTag() = default; };
    explicit DirectSyncWorker(PrivateTag) {}

    ~DirectSyncWorker() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        request_.notify_all();
        // Never block teardown on a stuck exporter. An idle helper is joined;
        // one still inside the ioctl is detached and exits on its own.
        if (!thread_.joinable()) return;
        if (busy_locked_snapshot()) thread_.detach();
        else thread_.join();
    }

    // Runs START on frame_fd with a deadline. On Result::started the returned
    // lease owns the END. Never blocks longer than the timeout.
    Result begin(int frame_fd, std::chrono::milliseconds timeout,
                 DmaSyncLease& lease, std::string& error) {
        std::unique_lock lock(mutex_);
        if (request_pending_) return Result::busy;
        const int worker_fd = ::fcntl(frame_fd, F_DUPFD_CLOEXEC, 0);
        if (worker_fd < 0) {
            error = errno_message("duplicate DMA-BUF for bounded CPU access");
            return Result::failed;
        }
        request_fd_ = worker_fd;
        request_pending_ = true;
        response_ready_ = false;
        abandoned_ = false;
        request_started_ns_ = steady_now_ns();
        request_.notify_all();
        if (!response_.wait_for(lock, timeout, [&] { return response_ready_; })) {
            // Leave the helper to finish and balance its own START. It clears
            // request_pending_ when it does, which is what makes the direct
            // path usable again.
            abandoned_ = true;
            return Result::timed_out;
        }
        const bool ok = result_ok_;
        const bool supported = result_supported_;
        error = std::move(result_error_);
        const int completed_fd = request_fd_;
        request_fd_ = -1;
        request_pending_ = false;
        response_ready_ = false;
        if (!ok) {
            ::close(completed_fd);
            return Result::failed;
        }
        if (!supported) {
            ::close(completed_fd);
            return Result::unsupported;
        }
        // Hand the helper's descriptor to the lease rather than duplicating
        // the frame descriptor again; both refer to the same dma_buf.
        lease = DmaSyncLease(completed_fd);
        return Result::started;
    }

    [[nodiscard]] bool busy() const {
        std::lock_guard lock(mutex_);
        return request_pending_;
    }

    // Age of an outstanding abandoned START, or zero when the helper is free.
    [[nodiscard]] std::uint64_t busy_age_ns() const {
        std::lock_guard lock(mutex_);
        if (!request_pending_) return 0;
        const auto now = steady_now_ns();
        return now > request_started_ns_ ? now - request_started_ns_ : 0;
    }

private:
    bool busy_locked_snapshot() const {
        std::lock_guard lock(mutex_);
        return request_pending_;
    }

    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            request_.wait(lock, [&] { return stopping_ || request_pending_; });
            if (stopping_ && !request_pending_) return;
            if (!request_pending_) continue;
            const int fd = request_fd_;
            lock.unlock();
            bool supported = false;
            std::string sync_error;
            const bool ok = invoke_dma_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ,
                                            supported, sync_error);
            lock.lock();
            if (abandoned_) {
                // The frame path gave up on this START. Balance it so the
                // exporter's CPU-access bookkeeping stays even, then make the
                // helper available again.
                lock.unlock();
                if (ok && supported) {
                    bool ignored_supported = true;
                    std::string ignored_error;
                    static_cast<void>(invoke_dma_sync(
                        fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ,
                        ignored_supported, ignored_error));
                }
                ::close(fd);
                lock.lock();
                request_fd_ = -1;
                request_pending_ = false;
                abandoned_ = false;
                response_ready_ = false;
                continue;
            }
            result_ok_ = ok;
            result_supported_ = supported;
            result_error_ = std::move(sync_error);
            response_ready_ = true;
            response_.notify_all();
            // The frame path owns request_fd_ from here; it clears the pending
            // flag once it has taken the result.
            request_.wait(lock, [&] { return stopping_ || !response_ready_; });
            if (stopping_ && !request_pending_) return;
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable request_;
    std::condition_variable response_;
    std::thread thread_;
    int request_fd_{-1};
    bool request_pending_{};
    bool response_ready_{};
    bool abandoned_{};
    bool stopping_{};
    std::uint64_t request_started_ns_{};
    bool result_ok_{};
    bool result_supported_{};
    std::string result_error_;
};

namespace {

bool descriptor_has_size(int fd, std::uint64_t minimum, struct stat& status,
                         std::string& error) {
    if (::fstat(fd, &status) < 0) {
        error = errno_message("fstat(direct frame)");
        return false;
    }
    if (status.st_size >= 0 && static_cast<std::uint64_t>(status.st_size) >= minimum)
        return true;
    // DMA-BUF exporters may leave st_size at zero. SEEK_END is the kernel ABI
    // for querying their allocation size; restore the offset for politeness.
    const off_t end = ::lseek(fd, 0, SEEK_END);
    if (end >= 0) static_cast<void>(::lseek(fd, 0, SEEK_SET));
    if (end >= 0 && static_cast<std::uint64_t>(end) >= minimum) return true;
    error = "direct frame descriptor is too small";
    return false;
}

bool validate_present_stride(std::uint32_t row_stride_bytes, bool direct,
                             PixelFormat format, std::size_t& frame_bytes,
                             std::string& error) {
    const std::uint32_t source_bpp = bytes_per_pixel(format);
    const std::uint32_t packed = packed_row_stride(kDisplayWidth, format);
    if (!direct) {
        if (row_stride_bytes != packed) {
            error = "staging presentations must use the native packed stride";
            return false;
        }
    } else if (row_stride_bytes < packed ||
               row_stride_bytes > kMaxFrameStride ||
               row_stride_bytes % source_bpp != 0) {
        error = "direct presentation has an invalid linear row stride";
        return false;
    }
    const auto required = static_cast<std::uint64_t>(row_stride_bytes) * kDisplayHeight;
    if (required > SIZE_MAX) {
        error = "presentation allocation size overflows this process";
        return false;
    }
    frame_bytes = static_cast<std::size_t>(required);
    return true;
}

// wake_fd is polled alongside the socket so a waiting server can be released
// without depending on signal delivery. Signal handlers are not a usable wake
// mechanism here: the vendor Quill library installs its own SIGTERM handler
// while it initializes, replacing the daemon's, so an EINTR-based design lost
// every shutdown request and the main loop polled forever. The caller keeps
// the signals blocked and reads them from a signalfd it passes here.
bool wait_for_readable(int fd, int wake_fd, int timeout_ms, std::string& error) {
    pollfd descriptors[2]{{fd, POLLIN, 0}, {wake_fd, POLLIN, 0}};
    const nfds_t count = wake_fd >= 0 ? 2 : 1;
    const int result = ::poll(descriptors, count, timeout_ms);
    if (result == 0) {
        error = kFrameReceiveIdle;
        return false;
    }
    if (result < 0) {
        error = errno == EINTR ? kFrameWaitInterrupted : errno_message("poll(frame socket)");
        return false;
    }
    if (count == 2 && (descriptors[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        // The caller owns the wake descriptor and drains it; report the same
        // interruption it would have seen from a signal so every caller keeps
        // its existing "re-check the run condition" path.
        error = kFrameWaitInterrupted;
        return false;
    }
    const pollfd& descriptor = descriptors[0];
    if ((descriptor.revents & POLLNVAL) != 0) {
        error = "frame-protocol socket is invalid";
        return false;
    }
    // POLLHUP/POLLERR are deliberately passed to accept/recv. Those syscalls
    // provide the concrete peer-disconnect or listener error without another
    // blocking wait.
    return (descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

bool write_packet(int fd, const void* data, std::size_t size, std::string& error) {
    const auto written = ::send(fd, data, size, MSG_NOSIGNAL);
    if (written < 0) {
        error = errno_message("send");
        return false;
    }
    if (static_cast<std::size_t>(written) != size) {
        error = "short frame-protocol packet write";
        return false;
    }
    return true;
}

bool write_packet_with_fd(int socket_fd, const void* data, std::size_t size,
                          int attached_fd, std::string& error) {
    if (attached_fd < 0) return write_packet(socket_fd, data, size, error);
    std::array<char, CMSG_SPACE(sizeof(int))> control{};
    iovec io{const_cast<void*>(data), size};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &attached_fd, sizeof(attached_fd));
    const auto written = ::sendmsg(socket_fd, &message, MSG_NOSIGNAL);
    if (written < 0) {
        error = errno_message("sendmsg(frame FD)");
        return false;
    }
    if (static_cast<std::size_t>(written) != size) {
        error = "short frame-protocol packet write";
        return false;
    }
    return true;
}

bool read_packet(int fd, void* data, std::size_t capacity, std::size_t& received,
                 std::string& error) {
    const auto result = ::recv(fd, data, capacity, 0);
    if (result == 0) {
        error = "frame-protocol peer disconnected";
        return false;
    }
    if (result < 0) {
        error = errno == EINTR ? kFrameWaitInterrupted : errno_message("recv");
        return false;
    }
    received = static_cast<std::size_t>(result);
    return true;
}

void close_descriptors(std::vector<int>& descriptors) {
    for (const int fd : descriptors) {
        if (fd >= 0) ::close(fd);
    }
    descriptors.clear();
}

bool read_packet_with_fds(int socket_fd, void* data, std::size_t capacity,
                          std::size_t& received, std::vector<int>& attached_fds,
                          std::string& error) {
    close_descriptors(attached_fds);
    std::array<char, CMSG_SPACE(sizeof(int))> control{};
    iovec io{data, capacity};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    const auto result = ::recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    if (result == 0) {
        error = "frame-protocol peer disconnected";
        return false;
    }
    if (result < 0) {
        // An idle client is not a broken one. The socket carries a receive
        // timeout so the daemon can notice shutdown, but a reader that simply
        // has nothing to present yet must keep its connection: tearing it down
        // costs the guest its next frame and a reconnect, which on this device
        // showed up as "the first tap does nothing, the second works".
        if (errno == EINTR) {
            error = kFrameWaitInterrupted;
            return false;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            error = kFrameReceiveIdle;
            return false;
        }
        error = errno_message("recvmsg");
        return false;
    }
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&message); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&message, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) {
            close_descriptors(attached_fds);
            error = "presentation contained an invalid descriptor set";
            return false;
        }
        const auto descriptor_bytes = cmsg->cmsg_len - CMSG_LEN(0);
        if (descriptor_bytes == 0 || descriptor_bytes % sizeof(int) != 0) {
            close_descriptors(attached_fds);
            error = "presentation contained an invalid descriptor set";
            return false;
        }
        const auto descriptor_count = descriptor_bytes / sizeof(int);
        const auto* descriptors = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
        attached_fds.insert(attached_fds.end(), descriptors,
                            descriptors + descriptor_count);
    }
    if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
        close_descriptors(attached_fds);
        error = "truncated frame-protocol packet or descriptor";
        return false;
    }
    if (attached_fds.size() > 1) {
        close_descriptors(attached_fds);
        error = "presentation attached more than one descriptor";
        return false;
    }
    received = static_cast<std::size_t>(result);
    return true;
}

bool set_io_timeout(int fd, std::string& error) {
    constexpr timeval timeout{3, 0};
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
        error = errno_message("setsockopt(frame timeout)");
        return false;
    }
    return true;
}

bool send_fd_with_hello(int socket_fd, int memory_fd, const ServerHelloWire& hello,
                        std::string& error) {
    std::array<char, CMSG_SPACE(sizeof(int))> control{};
    iovec io{const_cast<ServerHelloWire*>(&hello), sizeof(hello)};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();

    cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &memory_fd, sizeof(memory_fd));

    if (::sendmsg(socket_fd, &message, MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(hello))) {
        error = errno_message("sendmsg(SCM_RIGHTS)");
        return false;
    }
    return true;
}

bool receive_fd_with_hello(int socket_fd, int& memory_fd, ServerHelloWire& hello,
                           std::string& error) {
    std::array<char, CMSG_SPACE(sizeof(int))> control{};
    iovec io{&hello, sizeof(hello)};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();

    const auto result = ::recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    if (result != static_cast<ssize_t>(sizeof(hello))) {
        error = result < 0 ? errno_message("recvmsg(SCM_RIGHTS)") : "invalid server hello size";
        return false;
    }
    const cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
    if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 || cmsg == nullptr ||
        cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
        cmsg->cmsg_len != CMSG_LEN(sizeof(int)) ||
        CMSG_NXTHDR(&message, const_cast<cmsghdr*>(cmsg)) != nullptr) {
        error = "server hello did not contain exactly one shared-memory descriptor";
        return false;
    }
    std::memcpy(&memory_fd, CMSG_DATA(cmsg), sizeof(memory_fd));
    return true;
}

sockaddr_un unix_address(const std::string& path, std::string& error) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(address.sun_path)) {
        error = "Unix socket path is empty or too long";
        return {};
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return address;
}

int create_memfd(const char* name) {
    return static_cast<int>(::syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING));
}

} // namespace

bool Rect::empty() const noexcept { return width <= 0 || height <= 0; }

Rect Rect::clipped(std::int32_t max_width, std::int32_t max_height) const noexcept {
    const std::int64_t left = std::clamp<std::int64_t>(x, 0, max_width);
    const std::int64_t top = std::clamp<std::int64_t>(y, 0, max_height);
    const std::int64_t raw_right = static_cast<std::int64_t>(x) + width;
    const std::int64_t raw_bottom = static_cast<std::int64_t>(y) + height;
    const std::int64_t right = std::clamp<std::int64_t>(raw_right, 0, max_width);
    const std::int64_t bottom = std::clamp<std::int64_t>(raw_bottom, 0, max_height);
    if (right <= left || bottom <= top) return {};
    return {static_cast<std::int32_t>(left), static_cast<std::int32_t>(top),
            static_cast<std::int32_t>(right - left), static_cast<std::int32_t>(bottom - top)};
}

bool Rect::touches(const Rect& other) const noexcept {
    if (empty() || other.empty()) return false;
    const auto right = static_cast<std::int64_t>(x) + width;
    const auto bottom = static_cast<std::int64_t>(y) + height;
    const auto other_right = static_cast<std::int64_t>(other.x) + other.width;
    const auto other_bottom = static_cast<std::int64_t>(other.y) + other.height;
    return static_cast<std::int64_t>(x) <= other_right &&
           static_cast<std::int64_t>(other.x) <= right &&
           static_cast<std::int64_t>(y) <= other_bottom &&
           static_cast<std::int64_t>(other.y) <= bottom;
}

Rect Rect::united(const Rect& other) const noexcept {
    if (empty()) return other;
    if (other.empty()) return *this;
    const auto left = std::min(x, other.x);
    const auto top = std::min(y, other.y);
    const auto right = std::max<std::int64_t>(static_cast<std::int64_t>(x) + width,
                                              static_cast<std::int64_t>(other.x) + other.width);
    const auto bottom = std::max<std::int64_t>(static_cast<std::int64_t>(y) + height,
                                               static_cast<std::int64_t>(other.y) + other.height);
    return {left, top, static_cast<std::int32_t>(right - left),
            static_cast<std::int32_t>(bottom - top)};
}

bool validate_geometry(std::uint32_t width, std::uint32_t height, std::uint32_t stride,
                       PixelFormat format, std::string& error) {
    if (!supported_pixel_format(format)) {
        error = "unsupported pixel format";
        return false;
    }
    if (width != kDisplayWidth || height != kDisplayHeight ||
        stride != packed_row_stride(kDisplayWidth, format)) {
        error = "frame geometry must be exactly " + std::to_string(kDisplayWidth) + "x" +
                std::to_string(kDisplayHeight) + " with the format's packed stride";
        return false;
    }
    return true;
}

std::vector<Rect> normalize_damage(std::span<const Rect> damage, std::int32_t width,
                                   std::int32_t height) {
    std::vector<Rect> clipped;
    clipped.reserve(damage.size());
    for (const auto& rect : damage) {
        const auto candidate = rect.clipped(width, height);
        if (!candidate.empty()) clipped.push_back(candidate);
    }
    if (clipped.empty()) return {};

    // Build connected components of touching input rectangles. This avoids the
    // repeated erase-and-rescan loop that became cubic for fragmented damage.
    std::vector<std::size_t> parent(clipped.size());
    std::iota(parent.begin(), parent.end(), 0);
    const auto find_root = [&](std::size_t node) {
        while (parent[node] != node) {
            parent[node] = parent[parent[node]];
            node = parent[node];
        }
        return node;
    };
    for (std::size_t i = 0; i < clipped.size(); ++i) {
        for (std::size_t j = i + 1; j < clipped.size(); ++j) {
            if (!clipped[i].touches(clipped[j])) continue;
            const auto left_root = find_root(i);
            const auto right_root = find_root(j);
            if (left_root != right_root) parent[right_root] = left_root;
        }
    }

    std::vector<Rect> result;
    std::vector<std::size_t> component_roots;
    result.reserve(clipped.size());
    component_roots.reserve(clipped.size());
    for (std::size_t i = 0; i < clipped.size(); ++i) {
        const auto root = find_root(i);
        const auto existing = std::find(component_roots.begin(), component_roots.end(), root);
        if (existing == component_roots.end()) {
            component_roots.push_back(root);
            result.push_back(clipped[i]);
        } else {
            const auto index = static_cast<std::size_t>(existing - component_roots.begin());
            result[index] = result[index].united(clipped[i]).clipped(width, height);
        }
    }

    if (result.size() > kMaxDamageRects) {
        const auto area = [](const Rect& rect) {
            return static_cast<std::uint64_t>(rect.width) * rect.height;
        };
        std::sort(result.begin(), result.end(), [&](const Rect& left, const Rect& right) {
            if (area(left) != area(right)) return area(left) > area(right);
            if (left.y != right.y) return left.y < right.y;
            return left.x < right.x;
        });
        Rect overflow = result[kMaxDamageRects - 1];
        for (std::size_t i = kMaxDamageRects; i < result.size(); ++i)
            overflow = overflow.united(result[i]);
        result.resize(kMaxDamageRects);
        result.back() = overflow.clipped(width, height);
    }

    std::sort(result.begin(), result.end(), [](const Rect& left, const Rect& right) {
        if (left.y != right.y) return left.y < right.y;
        if (left.x != right.x) return left.x < right.x;
        if (left.height != right.height) return left.height < right.height;
        return left.width < right.width;
    });
    return result;
}

std::uint64_t damage_area(std::span<const Rect> damage, std::int32_t width,
                          std::int32_t height) {
    std::vector<Rect> clipped;
    std::vector<std::int32_t> y_edges;
    clipped.reserve(damage.size());
    y_edges.reserve(damage.size() * 2U);
    for (const auto& candidate : damage) {
        const auto rect = candidate.clipped(width, height);
        if (rect.empty()) continue;
        clipped.push_back(rect);
        y_edges.push_back(rect.y);
        y_edges.push_back(rect.y + rect.height);
    }
    if (clipped.empty()) return 0;
    std::sort(y_edges.begin(), y_edges.end());
    y_edges.erase(std::unique(y_edges.begin(), y_edges.end()), y_edges.end());

    std::uint64_t area = 0;
    std::vector<std::pair<std::int32_t, std::int32_t>> intervals;
    intervals.reserve(clipped.size());
    for (std::size_t band = 1; band < y_edges.size(); ++band) {
        const auto top = y_edges[band - 1U];
        const auto bottom = y_edges[band];
        if (bottom <= top) continue;
        intervals.clear();
        for (const auto& rect : clipped) {
            if (rect.y > top || rect.y + rect.height < bottom) continue;
            intervals.emplace_back(rect.x, rect.x + rect.width);
        }
        if (intervals.empty()) continue;
        std::sort(intervals.begin(), intervals.end());
        auto left = intervals.front().first;
        auto right = intervals.front().second;
        std::uint64_t covered = 0;
        for (std::size_t index = 1; index < intervals.size(); ++index) {
            if (intervals[index].first <= right) {
                right = std::max(right, intervals[index].second);
                continue;
            }
            covered += static_cast<std::uint64_t>(right - left);
            left = intervals[index].first;
            right = intervals[index].second;
        }
        covered += static_cast<std::uint64_t>(right - left);
        area += covered * static_cast<std::uint64_t>(bottom - top);
    }
    return area;
}

std::vector<Rect> coalesce_damage_for_submission(std::span<const Rect> damage,
                                                 std::int32_t width,
                                                 std::int32_t height) {
    auto result = normalize_damage(damage, width, height);
    const auto area = [](const Rect& rect) {
        return static_cast<std::uint64_t>(rect.width) * rect.height;
    };

    // A 32x32 tile is a useful approximation of one Quill submission's fixed
    // userspace/kernel/panel setup cost. On this panel every pixel inside a
    // driven rectangle visibly cycles even when its value did not change, so
    // uncovered fill is not a bandwidth cost but a flash of content the user
    // did not touch. The old budget allowed a quarter of the covered area as
    // fill - up to hundreds of thousands of unaffected pixels inverting per
    // merge, compounding as merged rectangles grew - and how much of the
    // screen flashed depended on the accidental layout of the damage.
    // Merging is therefore only ever free when the glued gap itself is
    // negligible; anything larger happens solely under the rectangle-count
    // cap, taking the cheapest pair each time.
    constexpr std::uint64_t fixed_call_cost_pixels = 32U * 32U * 2U;
    constexpr std::size_t maximum_submission_rects = 12;
    for (;;) {
        std::size_t best_left = result.size();
        std::size_t best_right = result.size();
        std::uint64_t best_extra = UINT64_MAX;
        for (std::size_t left = 0; left < result.size(); ++left) {
            for (std::size_t right = left + 1; right < result.size(); ++right) {
                const auto combined = result[left].united(result[right]).clipped(width, height);
                const auto covered = area(result[left]) + area(result[right]);
                const auto extra = area(combined) > covered ? area(combined) - covered : 0;
                if (extra < best_extra) {
                    best_left = left;
                    best_right = right;
                    best_extra = extra;
                }
            }
        }
        if (best_left == result.size()) break;
        if (best_extra > fixed_call_cost_pixels &&
            result.size() <= maximum_submission_rects)
            break;
        result[best_left] = result[best_left].united(result[best_right]).clipped(width, height);
        result.erase(result.begin() + static_cast<std::ptrdiff_t>(best_right));
    }
    std::sort(result.begin(), result.end(), [](const Rect& left, const Rect& right) {
        if (left.y != right.y) return left.y < right.y;
        return left.x < right.x;
    });
    return result;
}

std::vector<Rect> coalesce_precise_damage_for_submission(
    std::span<const Rect> damage, std::int32_t width, std::int32_t height,
    std::size_t maximum_rects) {
    if (maximum_rects == 0) return {};

    std::vector<Rect> result;
    result.reserve(damage.size());
    for (const auto& candidate : damage) {
        const auto clipped = candidate.clipped(width, height);
        if (!clipped.empty()) result.push_back(clipped);
    }
    if (result.empty()) return {};

    std::sort(result.begin(), result.end(), [](const Rect& left, const Rect& right) {
        if (left.y != right.y) return left.y < right.y;
        if (left.x != right.x) return left.x < right.x;
        if (left.height != right.height) return left.height < right.height;
        return left.width < right.width;
    });
    result.erase(std::unique(result.begin(), result.end()), result.end());

    const auto area = [](const Rect& rect) {
        return static_cast<std::uint64_t>(rect.width) * rect.height;
    };
    const auto overlap_area = [](const Rect& left, const Rect& right) {
        const auto x0 = std::max(left.x, right.x);
        const auto y0 = std::max(left.y, right.y);
        const auto x1 = std::min(left.x + left.width, right.x + right.width);
        const auto y1 = std::min(left.y + left.height, right.y + right.height);
        if (x1 <= x0 || y1 <= y0) return std::uint64_t{0};
        return static_cast<std::uint64_t>(x1 - x0) * (y1 - y0);
    };

    // First discard rectangles already covered by another one. This preserves
    // the exact union and prevents duplicate queued damage from consuming the
    // fragment budget.
    for (std::size_t index = 0; index < result.size();) {
        bool covered = false;
        for (std::size_t other = 0; other < result.size(); ++other) {
            if (index == other) continue;
            const auto& inner = result[index];
            const auto& outer = result[other];
            if (inner.x >= outer.x && inner.y >= outer.y &&
                inner.x + inner.width <= outer.x + outer.width &&
                inner.y + inner.height <= outer.y + outer.height) {
                covered = true;
                break;
            }
        }
        if (covered) result.erase(result.begin() + static_cast<std::ptrdiff_t>(index));
        else ++index;
    }

    struct MergeCandidate {
        std::uint64_t extra{};
        std::size_t left{};
        std::size_t right{};
        std::uint32_t left_version{};
        std::uint32_t right_version{};
    };
    struct MoreExpensive {
        bool operator()(const MergeCandidate& left,
                        const MergeCandidate& right) const noexcept {
            if (left.extra != right.extra) return left.extra > right.extra;
            if (left.left != right.left) return left.left > right.left;
            return left.right > right.right;
        }
    };
    const auto merge_extra = [&](const Rect& left, const Rect& right) {
        const auto combined = left.united(right).clipped(width, height);
        const auto covered = area(left) + area(right) -
                             overlap_area(left, right);
        return area(combined) > covered ? area(combined) - covered : 0;
    };

    // The former reducer rescanned every pair after every join (cubic in the
    // number of glyph runs and ~150 ms on the tablet). Keep a versioned heap
    // of pair costs instead: each join only adds pairs involving its new
    // rectangle, making the same deterministic decision in quadratic work.
    std::vector<std::uint8_t> active(result.size(), 1);
    std::vector<std::uint32_t> version(result.size(), 0);
    std::priority_queue<MergeCandidate, std::vector<MergeCandidate>,
                        MoreExpensive> candidates;
    const auto push_candidate = [&](std::size_t one, std::size_t two) {
        const auto left = std::min(one, two);
        const auto right = std::max(one, two);
        candidates.push({merge_extra(result[left], result[right]), left, right,
                         version[left], version[right]});
    };
    for (std::size_t left = 0; left < result.size(); ++left)
        for (std::size_t right = left + 1; right < result.size(); ++right)
            push_candidate(left, right);

    std::size_t active_count = result.size();
    while (!candidates.empty()) {
        const auto best = candidates.top();
        candidates.pop();
        if (!active[best.left] || !active[best.right] ||
            version[best.left] != best.left_version ||
            version[best.right] != best.right_version)
            continue;
        // Exact rectangular neighbours may always be joined. Once the count
        // is bounded, retain every non-zero gap instead of applying the
        // ordinary fixed-call-cost heuristic to visible pigment.
        if (best.extra != 0 && active_count <= maximum_rects) break;
        result[best.left] = result[best.left].united(result[best.right])
                                .clipped(width, height);
        ++version[best.left];
        active[best.right] = 0;
        ++version[best.right];
        --active_count;
        for (std::size_t other = 0; other < result.size(); ++other) {
            if (other != best.left && active[other])
                push_candidate(best.left, other);
        }
    }

    std::vector<Rect> compacted;
    compacted.reserve(active_count);
    for (std::size_t index = 0; index < result.size(); ++index)
        if (active[index]) compacted.push_back(result[index]);
    result = std::move(compacted);

    std::sort(result.begin(), result.end(), [](const Rect& left, const Rect& right) {
        if (left.y != right.y) return left.y < right.y;
        if (left.x != right.x) return left.x < right.x;
        if (left.height != right.height) return left.height < right.height;
        return left.width < right.width;
    });
    return result;
}

FrameClient::~FrameClient() { close(); }
FrameClient::FrameClient(FrameClient&& other) noexcept { *this = std::move(other); }

FrameClient& FrameClient::operator=(FrameClient&& other) noexcept {
    if (this == &other) return *this;
    close();
    socket_fd_ = std::exchange(other.socket_fd_, -1);
    memory_fd_ = std::exchange(other.memory_fd_, -1);
    mapping_ = std::exchange(other.mapping_, nullptr);
    bytes_per_buffer_ = std::exchange(other.bytes_per_buffer_, 0);
    mapping_size_ = std::exchange(other.mapping_size_, 0);
    last_sequence_ = std::exchange(other.last_sequence_, 0);
    format_ = std::exchange(other.format_, PixelFormat::xrgb8888);
    server_capabilities_ = std::exchange(other.server_capabilities_, 0);
    return *this;
}

bool FrameClient::connect_to(const std::string& socket_path, PixelFormat format,
                             std::string& error) {
    close();
    sockaddr_un address = unix_address(socket_path, error);
    if (!error.empty()) return false;
    socket_fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (socket_fd_ < 0) { error = errno_message("socket"); return false; }
    if (!set_io_timeout(socket_fd_, error)) { close(); return false; }
    if (::connect(socket_fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        error = errno_message("connect"); close(); return false;
    }
    const ClientHelloWire hello{kFrameMagic, kFrameProtocolVersion, sizeof(ClientHelloWire),
                                kDisplayWidth, kDisplayHeight,
                                packed_row_stride(kDisplayWidth, format),
                                static_cast<std::uint32_t>(format),
                                capability_direct_fd | capability_timing |
                                    capability_rgb565, 0};
    if (!write_packet(socket_fd_, &hello, sizeof(hello), error)) { close(); return false; }
    ServerHelloWire response{};
    if (!receive_fd_with_hello(socket_fd_, memory_fd_, response, error)) { close(); return false; }
    if (response.magic != kFrameMagic || response.version != kFrameProtocolVersion ||
        response.size != sizeof(ServerHelloWire) || response.status != 0 ||
        response.buffer_count != kBufferCount ||
        response.bytes_per_buffer != static_cast<std::uint64_t>(
            packed_row_stride(kDisplayWidth, format)) * kDisplayHeight ||
        (format == PixelFormat::rgb565 &&
         (response.capabilities & capability_rgb565) == 0) ||
        response.bytes_per_buffer > SIZE_MAX / kBufferCount) {
        error = "server returned an incompatible frame protocol response"; close(); return false;
    }
    bytes_per_buffer_ = static_cast<std::size_t>(response.bytes_per_buffer);
    mapping_size_ = bytes_per_buffer_ * kBufferCount;
    void* address_map = ::mmap(nullptr, mapping_size_, PROT_READ | PROT_WRITE, MAP_SHARED,
                               memory_fd_, 0);
    if (address_map == MAP_FAILED) {
        mapping_ = nullptr; error = errno_message("mmap(client frame buffers)"); close(); return false;
    }
    mapping_ = static_cast<std::byte*>(address_map);
    format_ = format;
    server_capabilities_ = response.capabilities;
    return true;
}

std::span<std::byte> FrameClient::buffer(std::uint32_t index) {
    if (mapping_ == nullptr || index >= kBufferCount) return {};
    return {mapping_ + bytes_per_buffer_ * index, bytes_per_buffer_};
}

bool FrameClient::present(const Present& value, std::string& error) {
    return present_packet(value, -1, error);
}

bool FrameClient::present_fd(const Present& value, int frame_fd, std::string& error) {
    if (!supports_direct_fd()) {
        error = "frame server does not support direct descriptors";
        return false;
    }
    if (frame_fd < 0) {
        error = "direct presentation requires a valid descriptor";
        return false;
    }
    if (value.pixel_format == PixelFormat::rgb565 && !supports_rgb565()) {
        error = "frame server did not negotiate RGB565";
        return false;
    }
    return present_packet(value, frame_fd, error);
}

bool FrameClient::disconnected() const noexcept {
    if (socket_fd_ < 0) return true;
    pollfd descriptor{socket_fd_, POLLIN, 0};
    int ready;
    do {
        ready = ::poll(&descriptor, 1, 0);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) return true;
    if (ready == 0) return false;
    if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return true;
    if ((descriptor.revents & POLLIN) != 0) {
        std::byte ignored{};
        const auto count = ::recv(socket_fd_, &ignored, sizeof(ignored),
                                  MSG_PEEK | MSG_DONTWAIT);
        if (count == 0) return true;
        if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return true;
    }
    return false;
}

bool FrameClient::present_packet(const Present& value, int frame_fd, std::string& error) {
    if (socket_fd_ < 0 || mapping_ == nullptr) { error = "frame client is not connected"; return false; }
    if (value.sequence == 0 || value.sequence <= last_sequence_) {
        error = "presentation sequence must be positive and strictly increasing"; return false;
    }
    if (value.buffer_index >= kBufferCount) { error = "invalid frame buffer index"; return false; }
    const auto damage = normalize_damage(value.damage);
    if (damage.empty()) { error = "presentation has no visible damage"; return false; }
    std::vector<std::byte> packet(sizeof(PresentWire) + damage.size() * sizeof(RectWire));
    const bool direct = frame_fd >= 0;
    const auto flags = direct ? present_flag_direct_fd : present_flag_none;
    const auto format = direct ? value.pixel_format : format_;
    const auto row_stride_bytes = direct
        ? value.row_stride_bytes
        : packed_row_stride(kDisplayWidth, format);
    std::size_t ignored_frame_bytes{};
    if (!validate_present_stride(row_stride_bytes, direct, format,
                                 ignored_frame_bytes, error))
        return false;
    const PresentWire header{kFrameMagic, kFrameProtocolVersion, sizeof(PresentWire),
                             value.sequence, value.timestamp_ns, value.buffer_index,
                             value.content_hints, static_cast<std::uint32_t>(damage.size()),
                             flags, static_cast<std::uint32_t>(format), row_stride_bytes,
                             value.acquire_wait_ns, value.copy_ns};
    std::memcpy(packet.data(), &header, sizeof(header));
    for (std::size_t i = 0; i < damage.size(); ++i) {
        const RectWire wire{damage[i].x, damage[i].y, damage[i].width, damage[i].height};
        std::memcpy(packet.data() + sizeof(header) + i * sizeof(wire), &wire, sizeof(wire));
    }
    if (!write_packet_with_fd(socket_fd_, packet.data(), packet.size(), frame_fd, error)) return false;
    PresentAckWire acknowledgement{};
    std::size_t received{};
    if (!read_packet(socket_fd_, &acknowledgement, sizeof(acknowledgement), received, error))
        return false;
    if (received != sizeof(acknowledgement) || acknowledgement.magic != kFrameMagic ||
        acknowledgement.version != kFrameProtocolVersion ||
        acknowledgement.size != sizeof(PresentAckWire) ||
        acknowledgement.sequence != value.sequence ||
        acknowledgement.buffer_index != value.buffer_index || acknowledgement.status != 0) {
        error = "invalid or rejected presentation acknowledgement";
        return false;
    }
    last_sequence_ = value.sequence;
    return true;
}

void FrameClient::close() {
    if (mapping_ != nullptr) ::munmap(mapping_, mapping_size_);
    if (memory_fd_ >= 0) ::close(memory_fd_);
    if (socket_fd_ >= 0) ::close(socket_fd_);
    socket_fd_ = -1; memory_fd_ = -1; mapping_ = nullptr;
    bytes_per_buffer_ = 0; mapping_size_ = 0; last_sequence_ = 0;
    format_ = PixelFormat::xrgb8888; server_capabilities_ = 0;
}

FrameServer::~FrameServer() { close(); }

bool FrameServer::listen_at(const std::string& socket_path, std::string& error) {
    close();
    sockaddr_un address = unix_address(socket_path, error);
    if (!error.empty()) return false;
    // A nonblocking listener closes the small poll->accept race: if a signal
    // arrives after poll reports readiness, accept4 can never restart into an
    // uninterruptible wait after the run condition changed.
    listen_fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listen_fd_ < 0) { error = errno_message("socket"); return false; }
    ::unlink(socket_path.c_str());
    if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        error = errno_message("bind"); close(); return false;
    }
    if (::chmod(socket_path.c_str(), 0660) < 0 || ::listen(listen_fd_, 1) < 0) {
        error = errno_message("chmod/listen"); close(); return false;
    }
    socket_path_ = socket_path;
    return true;
}

bool FrameServer::accept_one(std::string& error) {
    close_client();
    if (listen_fd_ < 0) { error = "frame server is not listening"; return false; }
    if (!wait_for_readable(listen_fd_, wake_fd_, -1, error)) return false;
    client_fd_ = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
    if (client_fd_ < 0) {
        error = (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                    ? kFrameWaitInterrupted
                    : errno_message("accept4");
        return false;
    }
    if (expected_peer_uid_) {
        LocalPeerIdentity identity;
        if (!read_local_peer_identity(client_fd_, identity) ||
            !authorize_local_uid(identity, *expected_peer_uid_)) {
            error = "unauthorized frame client";
            close_client();
            return false;
        }
    }
    if (!set_io_timeout(client_fd_, error)) { close_client(); return false; }
    if (!wait_for_readable(client_fd_, wake_fd_, 3000, error)) {
        if (error == kFrameReceiveIdle) error = "frame client hello timed out";
        close_client();
        return false;
    }
    ClientHelloWire hello{};
    std::size_t received{};
    if (!read_packet(client_fd_, &hello, sizeof(hello), received, error) ||
        received != sizeof(hello) || hello.magic != kFrameMagic ||
        hello.version != kFrameProtocolVersion || hello.size != sizeof(ClientHelloWire)) {
        if (error.empty()) error = "invalid frame client hello";
        close_client(); return false;
    }
    const auto hello_format = static_cast<PixelFormat>(hello.pixel_format);
    if (!validate_geometry(hello.width, hello.height, hello.stride,
                           hello_format, error) ||
        (hello_format == PixelFormat::rgb565 &&
         (hello.capabilities & capability_rgb565) == 0)) {
        if (error.empty()) error = "RGB565 requires explicit protocol capability";
        close_client(); return false;
    }
    bytes_per_buffer_ = static_cast<std::size_t>(hello.stride) * hello.height;
    mapping_size_ = bytes_per_buffer_ * kBufferCount;
    memory_fd_ = create_memfd("remarkable-android-frames");
    if (memory_fd_ < 0 || ::ftruncate(memory_fd_, static_cast<off_t>(mapping_size_)) < 0 ||
        ::fcntl(memory_fd_, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        error = errno_message("create shared frame buffers"); close_client(); return false;
    }
    void* address_map = ::mmap(nullptr, mapping_size_, PROT_READ | PROT_WRITE, MAP_SHARED,
                               memory_fd_, 0);
    if (address_map == MAP_FAILED) {
        mapping_ = nullptr; error = errno_message("mmap(server frame buffers)");
        close_client(); return false;
    }
    mapping_ = static_cast<std::byte*>(address_map);
    client_format_ = static_cast<PixelFormat>(hello.pixel_format);
    client_capabilities_ = hello.capabilities;
    auto server_capabilities = hello.capabilities &
        (capability_direct_fd | capability_timing | capability_repaint_ack |
         capability_exact_repair | capability_repaint_push | capability_rgb565);
    // Diagnostic gate: refusing the direct-FD capability at hello time makes
    // the already-deployed guest HWC fall back to gralloc-locked staging
    // copies and stop promoting the direct app layer - no guest change
    // needed, because the client re-reads capabilities on every reconnect.
    if (const char* no_direct = std::getenv("RM_FRAME_NO_DIRECT_FD");
        no_direct != nullptr && no_direct[0] == '1') {
        server_capabilities &= ~capability_direct_fd;
    }
    // Reversible mixed-version test gate. A new RGB565 guest first attempts a
    // format-3 hello; withholding the capability makes it close that half-size
    // mapping and reconnect with the established XRGB staging format. This is
    // also useful during a staggered host/guest rollout to prove that the
    // fallback produces pixels before RGB565 is made mandatory.
    if (const char* no_rgb565 = std::getenv("RM_FRAME_NO_RGB565");
        no_rgb565 != nullptr && no_rgb565[0] == '1') {
        server_capabilities &= ~capability_rgb565;
    }
    // A quarantine outlives the reconnect that caused it. Direct transfers
    // return only when the orphaned helper has actually finished, so a stuck
    // exporter cannot be handed the same buffer again on the next handshake.
    if (direct_quarantined_) {
        if (orphaned_sync_worker_ && !orphaned_sync_worker_->busy()) {
            orphaned_sync_worker_.reset();
        }
        if (orphaned_sync_worker_) {
            server_capabilities &= ~capability_direct_fd;
        } else {
            direct_quarantined_ = false;
            direct_quarantined_now_.store(false, std::memory_order_relaxed);
            direct_recoveries_.fetch_add(1, std::memory_order_relaxed);
            std::cerr << "frame transport: direct DMA-BUF ownership recovered; "
                         "re-advertising zero-copy transfers\n";
        }
    }
    const ServerHelloWire response{kFrameMagic, kFrameProtocolVersion, sizeof(ServerHelloWire),
                                   0, kBufferCount, bytes_per_buffer_,
                                   server_capabilities, 0};
    if (!send_fd_with_hello(client_fd_, memory_fd_, response, error)) { close_client(); return false; }
    negotiated_capabilities_ = server_capabilities;
    return true;
}

void FrameServer::quarantine_direct(std::string& error, std::uint64_t age_ns) {
    direct_quarantines_.fetch_add(1, std::memory_order_relaxed);
    direct_quarantined_now_.store(true, std::memory_order_relaxed);
    direct_quarantined_ = true;
    consecutive_cleanup_deferrals_ = 0;
    // Release this server's claim on the helper. If it is still inside the
    // ioctl it keeps its own descriptor and shared state alive, balances its
    // START whenever the exporter finally answers, and exits; nothing here
    // waits for it. The next handshake creates a fresh helper only once the
    // orphan has finished.
    orphaned_sync_worker_ = std::move(direct_sync_worker_);
    direct_sync_worker_.reset();
    error = "direct DMA-BUF ownership is stuck after " +
            std::to_string(age_ns / 1'000'000ULL) +
            " ms; falling back to staging transfers";
    close_client();
}

bool FrameServer::push_exact_repaint(std::string& error) {
    std::lock_guard lock(client_write_mutex_);
    if (client_fd_ < 0 || !supports_repaint_push()) return true;
    const PresentAckWire request{kFrameMagic, kFrameProtocolVersion,
                                 sizeof(PresentAckWire), present_control_exact_repaint,
                                 0, 0};
    return write_packet(client_fd_, &request, sizeof(request), error);
}

void FrameServer::request_repaint_after_ack() noexcept {
    if (supports_repaint_ack()) repaint_after_ack_ = true;
}

bool FrameServer::receive_one(const PresentCallback& callback, std::string& error) {
    return receive_one({}, callback, {}, error);
}

bool FrameServer::receive_one(const PresentCallback& consume,
                              const PostAckCallback& post_ack,
                              std::string& error) {
    return receive_one({}, consume, post_ack, error);
}

bool FrameServer::receive_one(const AdmissionCallback& admission,
                              const PresentCallback& consume,
                              const PostAckCallback& post_ack,
                              std::string& error, int idle_poll_ms) {
    if (client_fd_ < 0 || mapping_ == nullptr) { error = "frame server has no connected client"; return false; }
    // The request belongs to exactly one packet. Clear it before every wait so
    // a failed or interrupted receive cannot leak a request into a later ACK.
    repaint_after_ack_ = false;
    if (!wait_for_readable(client_fd_, wake_fd_, idle_poll_ms, error)) return false;
    std::array<std::byte, sizeof(PresentWire) +
                              kMaxDamageRects * sizeof(RectWire)> packet{};
    std::size_t received{};
    std::vector<int> frame_fds;
    if (!read_packet_with_fds(client_fd_, packet.data(), packet.size(), received,
                              frame_fds, error)) return false;
    const auto packet_begin_ns = steady_now_ns();
    const auto close_frame_fds = [&] { close_descriptors(frame_fds); };
    if (received < sizeof(PresentWire)) {
        close_frame_fds();
        error = "presentation packet is shorter than its header";
        return false;
    }
    PresentWire wire{};
    std::memcpy(&wire, packet.data(), sizeof(wire));
    if (wire.magic != kFrameMagic || wire.version != kFrameProtocolVersion ||
        wire.damage_count == 0 || wire.damage_count > kMaxDamageRects ||
        wire.buffer_index >= kBufferCount) {
        close_frame_fds(); error = "invalid presentation header"; return false;
    }
    if (wire.sequence == 0 || wire.sequence <= last_sequence_) {
        close_frame_fds(); error = "stale or non-monotonic presentation sequence"; return false;
    }
    if (wire.size != sizeof(PresentWire) ||
        received != sizeof(PresentWire) +
                    wire.damage_count * sizeof(RectWire)) {
        close_frame_fds(); error = "invalid presentation header"; return false;
    }
    const bool direct = (wire.flags & present_flag_direct_fd) != 0;
    FrameReceiveTimings timings{};
    timings.direct = direct;
    if ((wire.flags & ~present_flag_direct_fd) != 0 ||
        direct != (frame_fds.size() == 1) ||
        (direct && (client_capabilities_ & capability_direct_fd) == 0)) {
        close_frame_fds(); error = "presentation descriptor and flags disagree"; return false;
    }

    // Every accepted packet is SurfaceFlinger's complete composed scene.
    const int frame_fd = frame_fds.empty() ? -1 : frame_fds.front();
    std::size_t frame_bytes{};
    if (!validate_present_stride(wire.row_stride_bytes, direct,
                                static_cast<PixelFormat>(wire.pixel_format),
                                frame_bytes, error)) {
        close_frame_fds();
        return false;
    }
    const auto pixel_format = static_cast<PixelFormat>(wire.pixel_format);
    std::string geometry_error;
    if (!validate_geometry(kDisplayWidth, kDisplayHeight,
                           packed_row_stride(kDisplayWidth, pixel_format),
                           pixel_format, geometry_error) ||
        (pixel_format == PixelFormat::rgb565 &&
         (negotiated_capabilities_ & capability_rgb565) == 0) ||
        (!direct && pixel_format != client_format_)) {
        close_frame_fds(); error = "presentation has an incompatible pixel format"; return false;
    }
    Present value{wire.sequence, wire.timestamp_ns, wire.buffer_index, wire.content_hints,
                  pixel_format, wire.flags, wire.row_stride_bytes,
                  wire.acquire_wait_ns, wire.copy_ns, {}};
    value.damage.reserve(wire.damage_count);
    for (std::size_t i = 0; i < wire.damage_count; ++i) {
        RectWire rect{};
        std::memcpy(&rect, packet.data() + sizeof(wire) + i * sizeof(rect), sizeof(rect));
        value.damage.push_back({rect.x, rect.y, rect.width, rect.height});
    }
    value.damage = normalize_damage(value.damage);
    if (value.damage.empty()) {
        close_frame_fds(); error = "presentation damage is outside the display"; return false;
    }
    const auto acknowledge_without_pixels = [&](bool request_repaint,
                                                 bool fence_deferred) {
        timings.metadata_dropped = true;
        timings.fence_deferred = fence_deferred;
        close_frame_fds();
        const PresentAckWire acknowledgement{
            kFrameMagic, kFrameProtocolVersion, sizeof(PresentAckWire),
            request_repaint ? present_ack_repaint_requested : present_ack_ok,
            wire.buffer_index, wire.sequence};
        const auto ack_begin_ns = steady_now_ns();
        {
            std::lock_guard write_lock(client_write_mutex_);
            if (!write_packet(client_fd_, &acknowledgement,
                              sizeof(acknowledgement), error))
                return false;
        }
        const auto ack_end_ns = steady_now_ns();
        timings.acknowledgement_ns = ack_end_ns - ack_begin_ns;
        timings.packet_to_ack_ns = ack_end_ns - packet_begin_ns;
        last_sequence_ = wire.sequence;
        if (timing_observer_) timing_observer_(timings);
        return true;
    };
    if (admission) {
        const auto decision = admission(value);
        if (decision != Admission::consume) {
            const bool request_repaint =
                decision == Admission::acknowledge_and_repaint && supports_repaint_ack();
            return acknowledge_without_pixels(request_repaint, false);
        }
    }
    const std::byte* pixels_begin = nullptr;
    bool dma_sync_started = false;
    bool cpu_prep_started = false;
    DmaSyncLease dma_lease;
    DirectMapping* direct_mapping = nullptr;
    if (direct) {
        // Ordering matters. The render node is validated before any CPU-access
        // state exists, so a cold-boot open failure cannot return while a
        // START is outstanding. displayd starts before runtime-prepare
        // deliberately, so that failure is a real path: gpu-prepare creates the
        // node before SurfaceFlinger sends the first direct frame.
        if (!open_direct_render_node(error)) {
            close_frame_fds();
            return false;
        }
        auto phase_begin_ns = steady_now_ns();
        // The acquire fence normally makes this a 1-3 ms operation. Bound the
        // actual cache-maintenance ioctl rather than a racy fence snapshot; a
        // writer added after any snapshot can otherwise recreate the
        // host-completion dependency cycle.
        if (supports_repaint_ack()) {
            if (!direct_sync_worker_) direct_sync_worker_ = DirectSyncWorker::create();
            const auto sync_result = direct_sync_worker_->begin(
                frame_fd, std::chrono::milliseconds(kDirectSyncSoftDeadlineMs),
                dma_lease, error);
            switch (sync_result) {
                case DirectSyncWorker::Result::failed:
                    close_frame_fds();
                    return false;
                case DirectSyncWorker::Result::timed_out:
                case DirectSyncWorker::Result::busy: {
                    const bool stuck_helper =
                        sync_result == DirectSyncWorker::Result::busy;
                    const auto age_ns = direct_sync_worker_->busy_age_ns();
                    if (sync_result == DirectSyncWorker::Result::timed_out)
                        dma_sync_timeouts_.fetch_add(1, std::memory_order_relaxed);
                    else
                        cleanup_in_flight_deferrals_.fetch_add(1, std::memory_order_relaxed);
                    if (age_ns > cleanup_maximum_age_ns_.load(std::memory_order_relaxed))
                        cleanup_maximum_age_ns_.store(age_ns, std::memory_order_relaxed);
                    timings.dma_sync_timeout =
                        sync_result == DirectSyncWorker::Result::timed_out;
                    timings.cleanup_in_flight = stuck_helper;
                    timings.cleanup_age_ns = age_ns;
                    ++consecutive_cleanup_deferrals_;
                    // A single slow fence is recovered by the ACK below. A
                    // helper that stays blocked past the hard deadline, or a
                    // run of frames that never reach their pixels, means the
                    // exporter is not going to answer: withdraw the direct
                    // path so the guest reconnects onto staging copies of the
                    // same GPU-rendered framebuffer rather than showing
                    // nothing at all.
                    const bool hard_deadline_passed =
                        age_ns >= kDirectSyncHardDeadlineNs;
                    if (hard_deadline_passed ||
                        consecutive_cleanup_deferrals_ >= kDirectDeferralQuarantineLimit) {
                        quarantine_direct(error, age_ns);
                        return false;
                    }
                    return acknowledge_without_pixels(true, true);
                }
                case DirectSyncWorker::Result::unsupported:
                    dma_sync_started = false;
                    break;
                case DirectSyncWorker::Result::started:
                    dma_sync_started = true;
                    break;
            }
            timings.dma_sync_start_ns = steady_now_ns() - phase_begin_ns;
        } else {
            if (!synchronize_dma_buf(frame_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ,
                                     dma_sync_started, error)) {
                close_frame_fds();
                return false;
            }
            if (dma_sync_started) {
                const int owned = ::fcntl(frame_fd, F_DUPFD_CLOEXEC, 0);
                if (owned < 0) {
                    bool ignored_supported = true;
                    std::string ignored_error;
                    static_cast<void>(synchronize_dma_buf(
                        frame_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ,
                        ignored_supported, ignored_error));
                    error = errno_message("duplicate DMA-BUF for CPU access lease");
                    close_frame_fds();
                    return false;
                }
                dma_lease = DmaSyncLease(owned);
            }
            timings.dma_sync_start_ns = steady_now_ns() - phase_begin_ns;
        }
        consecutive_cleanup_deferrals_ = 0;
        phase_begin_ns = steady_now_ns();
        direct_mapping = map_direct_frame(frame_fd, frame_bytes, error);
        timings.mapping_ns = steady_now_ns() - phase_begin_ns;
        if (direct_mapping == nullptr) {
            // dma_lease ends CPU access on the way out.
            close_frame_fds();
            return false;
        }
        // The patched etnaviv exporter performs the cache invalidation in
        // DMA_BUF_IOCTL_SYNC START. Do not follow it with GEM_CPU_PREP: after
        // HWC returns its host-completion fence, BufferQueue is allowed to
        // enqueue a future write which depends on that fence. Its reservation
        // fence is visible immediately, so a second implicit wait creates a
        // cycle (host waits future write; future write waits host ACK) and the
        // guest eventually closes the socket. Only descriptors without the
        // dma-buf CPU-access ABI need the legacy import/prep fallback.
        if (!dma_sync_started) {
            phase_begin_ns = steady_now_ns();
            if (!begin_direct_cpu_access(*direct_mapping, error)) {
                // No lease is held in this branch, but keep the shape uniform:
                // every direct exit path leaves CPU access ended.
                close_frame_fds();
                return false;
            }
            cpu_prep_started = direct_mapping->drm_handle != 0;
            timings.cpu_prep_ns = steady_now_ns() - phase_begin_ns;
        }
        pixels_begin = static_cast<const std::byte*>(direct_mapping->mapping);
    } else {
        pixels_begin = mapping_ + bytes_per_buffer_ * wire.buffer_index;
    }
    const std::span<const std::byte> pixels(
        pixels_begin, direct ? frame_bytes : bytes_per_buffer_);
    const auto consume_begin_ns = steady_now_ns();
    bool callback_succeeded = consume(value, pixels, error);
    timings.consume_ns = steady_now_ns() - consume_begin_ns;
    bool cpu_fini_succeeded = true;
    if (direct && cpu_prep_started) {
        const auto phase_begin_ns = steady_now_ns();
        std::string fini_error;
        cpu_fini_succeeded = end_direct_cpu_access(*direct_mapping, fini_error);
        timings.cpu_fini_ns = steady_now_ns() - phase_begin_ns;
        if (!cpu_fini_succeeded && callback_succeeded) error = std::move(fini_error);
    }
    bool sync_succeeded = true;
    if (direct && dma_lease.held()) {
        std::string sync_error;
        sync_succeeded = dma_lease.release(&timings.dma_sync_end_ns, &sync_error);
        if (!sync_succeeded && callback_succeeded && cpu_fini_succeeded)
            error = std::move(sync_error);
    }
    close_frame_fds();
    if (!callback_succeeded || !cpu_fini_succeeded || !sync_succeeded) {
        const PresentAckWire rejected{kFrameMagic, kFrameProtocolVersion,
                                      sizeof(PresentAckWire), -EIO, wire.buffer_index,
                                      wire.sequence};
        std::string ignored;
        {
            std::lock_guard write_lock(client_write_mutex_);
            static_cast<void>(write_packet(client_fd_, &rejected, sizeof(rejected), ignored));
        }
        return false;
    }
    const auto acknowledgement_status = repaint_after_ack_ && supports_repaint_ack()
        ? present_ack_repaint_requested : present_ack_ok;
    const PresentAckWire acknowledgement{kFrameMagic, kFrameProtocolVersion,
                                         sizeof(PresentAckWire), acknowledgement_status,
                                         wire.buffer_index, wire.sequence};
    const auto ack_begin_ns = steady_now_ns();
    {
        std::lock_guard write_lock(client_write_mutex_);
        if (!write_packet(client_fd_, &acknowledgement, sizeof(acknowledgement), error))
            return false;
    }
    const auto ack_end_ns = steady_now_ns();
    timings.acknowledgement_ns = ack_end_ns - ack_begin_ns;
    timings.packet_to_ack_ns = ack_end_ns - packet_begin_ns;
    last_sequence_ = wire.sequence;
    bool post_ack_succeeded = true;
    if (post_ack) {
        const auto post_ack_begin_ns = steady_now_ns();
        post_ack_succeeded = post_ack(error);
        timings.post_ack_ns = steady_now_ns() - post_ack_begin_ns;
    }
    if (timing_observer_) timing_observer_(timings);
    return post_ack_succeeded;
}

bool FrameServer::set_direct_render_node(const std::string& path, std::string& error) {
    release_direct_mappings();
    if (direct_render_fd_ >= 0) ::close(direct_render_fd_);
    direct_render_fd_ = -1;
    direct_render_path_ = path;
    if (path.empty()) return true;
    if (::access(path.c_str(), F_OK) < 0) {
        // ENOENT is the normal cold-boot ordering; defer the open until the
        // first direct presentation. Other errors are surfaced by that open.
        if (errno == ENOENT) return true;
        error = errno_message("access(etnaviv render node)");
        return false;
    }
    return open_direct_render_node(error);
}

bool FrameServer::open_direct_render_node(std::string& error) {
    if (direct_render_fd_ >= 0 || direct_render_path_.empty()) return true;
    const int fd = ::open(direct_render_path_.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        error = errno_message("open(etnaviv render node)");
        return false;
    }
    std::array<char, 32> driver_name{};
    drm_version version{};
    version.name_len = driver_name.size() - 1U;
    version.name = driver_name.data();
    if (::ioctl(fd, DRM_IOCTL_VERSION, &version) < 0 ||
        std::string(driver_name.data()) != "etnaviv") {
        error = "direct render node is not etnaviv";
        ::close(fd);
        return false;
    }
    direct_render_fd_ = fd;
    return true;
}

FrameServer::DirectMapping* FrameServer::map_direct_frame(
    int frame_fd, std::size_t mapping_size, std::string& error) {
    struct stat status{};
    if (!descriptor_has_size(frame_fd, mapping_size, status, error)) return nullptr;
    for (auto& entry : direct_mappings_) {
        if (entry.mapping != nullptr &&
            entry.device == static_cast<unsigned long>(status.st_dev) &&
            entry.inode == static_cast<unsigned long>(status.st_ino) &&
            entry.mapping_size == mapping_size) {
            entry.last_used = ++direct_mapping_clock_;
            return &entry;
        }
    }
    void* mapping = ::mmap(nullptr, mapping_size, PROT_READ, MAP_SHARED, frame_fd, 0);
    if (mapping == MAP_FAILED) {
        error = errno_message("mmap(direct frame)");
        return nullptr;
    }
    static_cast<void>(::madvise(mapping, mapping_size, MADV_WILLNEED));
    auto* slot = &direct_mappings_[0];
    for (auto& entry : direct_mappings_) {
        if (entry.mapping == nullptr) { slot = &entry; break; }
        if (entry.last_used < slot->last_used) slot = &entry;
    }
    release_direct_mapping(*slot);
    std::uint32_t drm_handle = 0;
    if (direct_render_fd_ >= 0) {
        drm_prime_handle prime{};
        prime.fd = frame_fd;
        if (::ioctl(direct_render_fd_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
            error = errno_message("DRM_IOCTL_PRIME_FD_TO_HANDLE");
            ::munmap(mapping, mapping_size);
            return nullptr;
        }
        drm_handle = prime.handle;
    }
    *slot = DirectMapping{static_cast<unsigned long>(status.st_dev),
                          static_cast<unsigned long>(status.st_ino), mapping,
                          mapping_size, ++direct_mapping_clock_, drm_handle};
    return slot;
}

bool FrameServer::begin_direct_cpu_access(const DirectMapping& mapping,
                                          std::string& error) {
    if (direct_render_fd_ < 0 || mapping.drm_handle == 0) return true;
    timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        error = errno_message("clock_gettime(etnaviv CPU prep)");
        return false;
    }
    drm_etnaviv_gem_cpu_prep prep{};
    prep.handle = mapping.drm_handle;
    prep.op = ETNA_PREP_READ;
    prep.timeout.tv_sec = now.tv_sec + 5;
    prep.timeout.tv_nsec = now.tv_nsec;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (::ioctl(direct_render_fd_, DRM_IOCTL_ETNAVIV_GEM_CPU_PREP, &prep) == 0)
            return true;
        if (errno == EINTR || errno == EAGAIN) continue;
        error = errno_message("DRM_IOCTL_ETNAVIV_GEM_CPU_PREP");
        return false;
    }
    error = "DRM_IOCTL_ETNAVIV_GEM_CPU_PREP remained interrupted";
    return false;
}

bool FrameServer::end_direct_cpu_access(const DirectMapping& mapping,
                                        std::string& error) {
    if (direct_render_fd_ < 0 || mapping.drm_handle == 0) return true;
    drm_etnaviv_gem_cpu_fini fini{};
    fini.handle = mapping.drm_handle;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (::ioctl(direct_render_fd_, DRM_IOCTL_ETNAVIV_GEM_CPU_FINI, &fini) == 0)
            return true;
        if (errno == EINTR || errno == EAGAIN) continue;
        error = errno_message("DRM_IOCTL_ETNAVIV_GEM_CPU_FINI");
        return false;
    }
    error = "DRM_IOCTL_ETNAVIV_GEM_CPU_FINI remained interrupted";
    return false;
}

void FrameServer::release_direct_mapping(DirectMapping& mapping) {
    if (mapping.mapping != nullptr) ::munmap(mapping.mapping, mapping.mapping_size);
    if (direct_render_fd_ >= 0 && mapping.drm_handle != 0) {
        drm_gem_close close{};
        close.handle = mapping.drm_handle;
        static_cast<void>(::ioctl(direct_render_fd_, DRM_IOCTL_GEM_CLOSE, &close));
    }
    mapping = DirectMapping{};
}

void FrameServer::release_direct_mappings() {
    for (auto& entry : direct_mappings_) release_direct_mapping(entry);
    direct_mapping_clock_ = 0;
}

void FrameServer::close_client() {
    release_direct_mappings();
    if (mapping_ != nullptr) ::munmap(mapping_, mapping_size_);
    if (memory_fd_ >= 0) ::close(memory_fd_);
    if (client_fd_ >= 0) ::close(client_fd_);
    client_fd_ = -1; memory_fd_ = -1; mapping_ = nullptr;
    bytes_per_buffer_ = 0; mapping_size_ = 0; last_sequence_ = 0;
    client_format_ = PixelFormat::xrgb8888; client_capabilities_ = 0;
    negotiated_capabilities_ = 0;
    repaint_after_ack_ = false;
}

void FrameServer::close() {
    close_client();
    if (direct_render_fd_ >= 0) ::close(direct_render_fd_);
    direct_render_fd_ = -1;
    direct_render_path_.clear();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    listen_fd_ = -1;
    if (!socket_path_.empty()) ::unlink(socket_path_.c_str());
    socket_path_.clear();
}

} // namespace rm::android
