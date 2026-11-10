// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
// Bluetooth HCI bridge between the host kernel and the Android container.
//
// Android's Bluetooth stack expects to own the controller outright: its HAL
// asks a vendor library for one file descriptor carrying H4-framed HCI, and
// then speaks the whole protocol itself. On Linux that descriptor is an
// AF_BLUETOOTH socket opened with HCI_CHANNEL_USER, which detaches the
// controller from the kernel's own BlueZ stack and hands it over exclusively.
//
// That socket cannot be opened inside the container: net/bluetooth's
// bt_sock_create() rejects any network namespace other than the initial one.
// The host therefore owns one user-channel lease for the daemon's full
// lifetime and pumps its bytes over a Unix socket bind-mounted into the guest.
// Keeping the lease across guest HAL reconnects is essential on the Paper Pro:
// closing it lets BlueZ reclaim hci0 and makes the NXP driver repeatedly move
// the UART between 115200 and 3 Mbaud.

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rm_android/bluetooth_recovery.h"
#include "rm_android/control_auth.hpp"

namespace {

// From <bluetooth/bluetooth.h> and <bluetooth/hci.h>, which the host SDK does
// not ship. The ABI is kernel UAPI and stable.
constexpr int kAfBluetooth = 31;
constexpr int kBtProtoHci = 1;
constexpr int kHciChannelUser = 1;
constexpr unsigned long kHciDevDown = 0x400448ca; // _IOW('H', 202, int)

struct SockaddrHci {
    sa_family_t family;
    unsigned short dev;
    unsigned short channel;
};

std::atomic_bool running{true};
std::atomic<int> controller_available{-1}; // -1 unknown, 0 unavailable, 1 ready
std::mutex reconcile_mutex;
std::condition_variable reconcile_changed;

void stop(int) {
    running = false;
}

std::string errno_message(const char* what) {
    return std::string(what) + ": " + std::strerror(errno);
}

bool install_signal_handler(int signal, void (*handler)(int), std::string& error) {
    struct sigaction action {};
    action.sa_handler = handler;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (::sigaction(signal, &action, nullptr) == 0) return true;
    error = errno_message("sigaction");
    return false;
}

// Keep the payload independent of libsystemd while still giving sessiond an
// exact readiness boundary. The daemon reports ready after its first bounded
// claim attempt; a missing controller is a degraded feature, not a reason to
// hold the entire Android boot indefinitely.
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
        error = errno_message("systemd notify socket");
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
    const auto sent = ::sendto(fd, message.data(), message.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr*>(&address), address_size);
    const int saved = errno;
    ::close(fd);
    if (sent == static_cast<ssize_t>(message.size())) return true;
    errno = saved;
    error = errno_message("systemd notify");
    return false;
}

bool run_quiet(const char* const argv[], std::chrono::milliseconds timeout =
                                             std::chrono::seconds(5)) {
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null_fd >= 0) {
            ::dup2(null_fd, STDIN_FILENO);
            ::dup2(null_fd, STDOUT_FILENO);
            ::dup2(null_fd, STDERR_FILENO);
        }
        ::execv(argv[0], const_cast<char* const*>(argv));
        ::_exit(127);
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid)
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (result < 0 && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ::kill(pid, SIGTERM);
    for (int attempt = 0; attempt < 5; ++attempt) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) return false;
        if (result < 0 && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return false;
}

bool controller_recovery_candidate(std::string_view error, int failures) {
    if (error == "controller did not answer" ||
        error == "controller did not acknowledge the command")
        return true;

    // A failed HCI setup keeps hci0 busy in the kernel until its command
    // timeout expires. Do not cycle the shared radio for a transient owner;
    // only treat a sustained busy streak as the same wedged-controller state.
    return failures >= 5 &&
           error.find("bind(HCI_CHANNEL_USER): Device or resource busy") !=
               std::string_view::npos;
}

bool recover_controller(const std::string& helper) {
    if (helper.empty()) return false;
    const char* const argv[] = {helper.c_str(), nullptr};
    return run_quiet(argv, std::chrono::seconds(45));
}

bool guest_boot_completed() {
    const char* const argv[] = {"/usr/bin/runc", "exec", "rm-android",
                                "/system/bin/sh", "-c",
                                "[ \"$(getprop sys.boot_completed)\" = 1 ]",
                                nullptr};
    return run_quiet(argv);
}

bool guest_prefers_bluetooth() {
    const char* const argv[] = {"/usr/bin/runc", "exec", "rm-android",
                                "/system/bin/sh", "-c",
                                "[ \"$(settings get global bluetooth_on)\" = 1 ]",
                                nullptr};
    return run_quiet(argv);
}

bool set_guest_bluetooth(bool enabled) {
    if (enabled) {
        const char* const argv[] = {"/usr/bin/runc", "exec", "rm-android",
                                    "/system/bin/svc", "bluetooth", "enable", nullptr};
        return run_quiet(argv);
    }

    // `svc bluetooth disable` persists bluetooth_on=0. That would turn a
    // transient host-controller failure into a permanent user-visible off
    // preference, so restore the setting after asking BluetoothManager to
    // quiesce the crashing stack. BluetoothManager does not observe direct
    // writes to this setting; the radio remains internally off until the
    // bridge calls `svc bluetooth enable` after a successful later claim.
    const char* const argv[] = {
        "/usr/bin/runc", "exec", "rm-android", "/system/bin/sh", "-c",
        "svc bluetooth disable; disable_result=$?; "
        "timeout 7 cmd bluetooth_manager wait-for-state:STATE_OFF; wait_result=$?; "
        "settings put global bluetooth_on 1; "
        "[ \"$disable_result\" -eq 0 ] && [ \"$wait_result\" -eq 0 ]",
        nullptr};
    // The inner state wait is deliberately seven seconds. Give it enough
    // outer process budget to complete rather than killing the command while
    // it is still quiescing BluetoothManager.
    return run_quiet(argv, std::chrono::seconds(9));
}

void request_guest_reconcile(bool available) {
    controller_available.store(available ? 1 : 0);
    reconcile_changed.notify_all();
}

// Android treats a transport that will not answer as fatal and repeatedly
// aborts its Bluetooth process. Suppress that loop while the controller is
// unavailable, but never turn on an adapter whose persisted user preference
// is off. A successful later claim restores an on preference automatically.
bool apply_guest_controller_state(int available) {
    // Restoration must wait until SettingsProvider is authoritative. Without
    // this ordering, an early failed `settings get` is indistinguishable from
    // an intentional off preference and the reconciler can mark a recovered
    // controller applied without ever enabling it.
    if (available == 1 && !guest_boot_completed()) return false;
    const bool preferred_on = guest_prefers_bluetooth();
    if (!preferred_on) {
        // Keep checking while unavailable so a later user enable is caught;
        // when available, an off preference is already fully reconciled.
        return available == 1;
    }

    // Suppression must work during early boot. Waiting for boot_completed here
    // lets the Bluetooth process restart against a temporarily absent broker
    // socket and turns a short controller reclaim into a force-close loop.
    // Restoration is gated above so we do not compete with Android's normal
    // boot-time service ordering.
    if (!set_guest_bluetooth(available == 1)) return false;
    std::cerr << "bluetooth bridge: guest bluetooth "
              << (available == 1 ? "restored" : "suppressed")
              << " (controller " << (available == 1 ? "ready" : "unavailable")
              << ")\n";
    return true;
}

void reconcile_guest_bluetooth() {
    int applied = -1;
    std::unique_lock lock(reconcile_mutex);
    while (running) {
        const int desired = controller_available.load();
        if (desired >= 0 && desired != applied) {
            lock.unlock();
            if (apply_guest_controller_state(desired)) applied = desired;
            lock.lock();
        }

        // A notification makes controller recovery immediate. While the
        // controller is unavailable, periodically re-check Android so a user
        // attempt to turn the adapter back on cannot revive the crash loop.
        // CLOCK_MONOTONIC timers do not wake the tablet from suspend.
        const auto changed = [desired] {
            return !running || controller_available.load() != desired;
        };
        if (desired == 1 && applied == desired) {
            reconcile_changed.wait(lock, changed);
        } else {
            const auto interval = desired == 0 && applied == desired
                                      ? std::chrono::seconds(60)
                                      : std::chrono::seconds(5);
            reconcile_changed.wait_for(lock, interval, changed);
        }
        if (desired == 0) applied = -1;
    }
}

int open_hci_user_channel(int index, std::string& error);

bool hci_command(int fd, unsigned short opcode, std::array<unsigned char, 8>* payload,
                 std::string& error) {
    const unsigned char command[]{0x01, static_cast<unsigned char>(opcode & 0xFF),
                                  static_cast<unsigned char>(opcode >> 8), 0x00};
    if (::write(fd, command, sizeof(command)) != static_cast<ssize_t>(sizeof(command))) {
        error = errno_message("write(HCI command)");
        return false;
    }
    // Command Complete carries the opcode it answers, so unrelated events
    // emitted by a just-reset controller are skipped.
    for (int attempt = 0; attempt < 32; ++attempt) {
        pollfd waiting{fd, POLLIN, 0};
        const int ready = ::poll(&waiting, 1, 2000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) {
            error = ready == 0 ? "controller did not answer" : errno_message("poll(HCI)");
            return false;
        }
        if ((waiting.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            error = "controller closed during initialisation";
            return false;
        }
        std::array<unsigned char, 260> event{};
        const auto received = ::read(fd, event.data(), event.size());
        if (received < 7) continue;
        constexpr unsigned char kEventPacket = 0x04;
        constexpr unsigned char kCommandComplete = 0x0E;
        if (event[0] != kEventPacket || event[1] != kCommandComplete) continue;
        const unsigned short answered =
            static_cast<unsigned short>(event[4] | (event[5] << 8));
        if (answered != opcode) continue;
        if (event[6] != 0x00) {
            error = "controller rejected an initialisation command";
            return false;
        }
        if (payload != nullptr && received >= 13)
            std::memcpy(payload->data(), event.data() + 7, 6);
        return true;
    }
    error = "controller did not acknowledge the command";
    return false;
}

bool publish_controller_address(int fd, const std::string& path, std::string& error) {
    constexpr unsigned short kHciReset = 0x0C03;
    constexpr unsigned short kHciReadBdAddr = 0x1009;
    std::array<unsigned char, 8> address{};
    if (!hci_command(fd, kHciReset, nullptr, error) ||
        !hci_command(fd, kHciReadBdAddr, &address, error))
        return false;

    char text[18];
    std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                  address[5], address[4], address[3], address[2], address[1], address[0]);
    const int out = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        error = errno_message("open(bdaddr file)");
        return false;
    }
    const auto written = ::write(out, text, std::strlen(text));
    ::close(out);
    if (written != static_cast<ssize_t>(std::strlen(text))) {
        error = "could not write the controller address";
        return false;
    }
    // Do not expose the device identity in the journal.
    std::cerr << "bluetooth bridge: controller address published\n";
    return true;
}

bool probe_idle_controller(int fd, std::string& error) {
    // The container can spend tens of seconds in package/runtime setup after
    // btd acquires HCI_CHANNEL_USER. On IW612 an otherwise idle user channel
    // can then pass the one-time claim probe but stop answering Android's
    // fuller startup. A harmless command-complete transaction keeps the
    // clientless lease live and, more importantly, detects that condition
    // before Android connects and hits StackManager's fatal timeout.
    constexpr unsigned short kHciReadBdAddr = 0x1009;
    return hci_command(fd, kHciReadBdAddr, nullptr, error);
}

// HCI_CHANNEL_USER only binds while the controller is not in use by the
// kernel's stack, so the device is taken down first. HCIDEVDOWN on an already
// down controller reports EALREADY, which is success for our purposes.
bool release_controller_from_kernel(int index, std::string& error) {
    const int control = ::socket(kAfBluetooth, SOCK_RAW | SOCK_CLOEXEC, kBtProtoHci);
    if (control < 0) {
        error = errno_message("socket(AF_BLUETOOTH control)");
        return false;
    }
    const int result = ::ioctl(control, kHciDevDown, index);
    const int failure = errno;
    ::close(control);
    if (result < 0 && failure != EALREADY && failure != ENODEV) {
        errno = failure;
        error = errno_message("ioctl(HCIDEVDOWN)");
        return false;
    }
    return true;
}

int open_hci_user_channel(int index, std::string& error) {
    if (!release_controller_from_kernel(index, error)) return -1;
    const int fd = ::socket(kAfBluetooth, SOCK_RAW | SOCK_CLOEXEC, kBtProtoHci);
    if (fd < 0) {
        error = errno_message("socket(AF_BLUETOOTH)");
        return -1;
    }
    SockaddrHci address{};
    address.family = kAfBluetooth;
    address.dev = static_cast<unsigned short>(index);
    address.channel = kHciChannelUser;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        error = errno_message("bind(HCI_CHANNEL_USER)");
        ::close(fd);
        return -1;
    }
    return fd;
}

int listen_on(const std::string& path, unsigned uid, unsigned gid, std::string& error) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = errno_message("socket(AF_UNIX)");
        return -1;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        error = "bluetooth bridge socket path is too long";
        ::close(fd);
        return -1;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    ::unlink(path.c_str());
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        error = errno_message("bind(bluetooth bridge)");
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    if (::chmod(path.c_str(), 0660) < 0) {
        error = errno_message("chmod(bluetooth bridge)");
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    struct stat metadata {};
    if (::lstat(path.c_str(), &metadata) < 0 ||
        ((metadata.st_uid != uid || metadata.st_gid != gid) &&
         ::chown(path.c_str(), uid, gid) < 0) ||
        ::listen(fd, 1) < 0) {
        error = errno_message("configure/listen(bluetooth bridge)");
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    return fd;
}

bool write_all(int fd, const std::byte* data, std::size_t size, std::string& error) {
    while (size > 0) {
        const auto written = ::write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            error = errno_message("write");
            return false;
        }
        if (written == 0) {
            error = "peer closed while writing";
            return false;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
    return true;
}

enum class H4FrameState { incomplete, complete, invalid };

// A Unix SOCK_STREAM does not preserve the writes made by Android's vendor
// library. Sparse controller commands often arrive one-per-read by accident,
// but A2DP ACL traffic is immediately split and coalesced. The kernel HCI user
// channel, in contrast, accepts exactly one H4 packet per write and rejects a
// partial or multi-packet blob with EINVAL. Recover the packet boundaries
// before crossing that API boundary.
H4FrameState h4_packet_size(const std::byte* data, std::size_t available,
                            std::size_t& packet_size, std::string& error) {
    if (available == 0) return H4FrameState::incomplete;
    const auto octet = [data](std::size_t index) {
        return std::to_integer<unsigned int>(data[index]);
    };
    std::size_t header_size = 0;
    std::size_t payload_size = 0;
    switch (octet(0)) {
        case 0x01: // HCI command: type, opcode[2], parameter length.
            header_size = 4;
            if (available < header_size) return H4FrameState::incomplete;
            payload_size = octet(3);
            break;
        case 0x02: // ACL data: type, handle[2], data length[2].
            header_size = 5;
            if (available < header_size) return H4FrameState::incomplete;
            payload_size = octet(3) | (octet(4) << 8);
            break;
        case 0x03: // Synchronous data: type, handle[2], data length.
            header_size = 4;
            if (available < header_size) return H4FrameState::incomplete;
            payload_size = octet(3);
            break;
        case 0x04: // Event packets are accepted for test transports/symmetry.
            header_size = 3;
            if (available < header_size) return H4FrameState::incomplete;
            payload_size = octet(2);
            break;
        case 0x05: // ISO data: the low 14 bits are the data length.
            header_size = 5;
            if (available < header_size) return H4FrameState::incomplete;
            payload_size = (octet(3) | (octet(4) << 8)) & 0x3fffU;
            break;
        default:
            error = "invalid H4 packet type from guest";
            return H4FrameState::invalid;
    }
    packet_size = header_size + payload_size;
    return available < packet_size ? H4FrameState::incomplete : H4FrameState::complete;
}

bool write_hci_packet(int fd, const std::byte* data, std::size_t size,
                      std::string& error) {
    ssize_t written;
    do {
        written = ::write(fd, data, size);
    } while (written < 0 && errno == EINTR);
    if (written == static_cast<ssize_t>(size)) return true;
    if (written < 0) {
        error = errno_message("write(HCI packet)");
    } else {
        error = "short write to HCI packet socket";
    }
    return false;
}

enum class PumpResult { guest_closed, controller_closed, stopping };

// Pumps one guest session. Android starts every HAL transport with HCI Reset,
// but the physical IW612 can stop answering that reset after its previous
// Android owner exits. The caller therefore recycles HCI_CHANNEL_USER after a
// disconnect and re-runs the bounded reset/address probe before publishing a
// fresh guest socket. Process-level ownership remains continuous: the runtime
// marker keeps stock BlueZ excluded during the short descriptor handoff.
PumpResult pump(int client_fd, int hci_fd) {
    std::array<std::byte, 4096> buffer{};
    std::vector<std::byte> guest_bytes;
    // Largest possible H4 ACL packet (type + 4-byte header + uint16 payload).
    constexpr std::size_t kMaximumH4Packet = 1U + 4U + 65535U;
    guest_bytes.reserve(buffer.size() * 2U);
    while (running) {
        pollfd fds[2]{{client_fd, POLLIN, 0}, {hci_fd, POLLIN, 0}};
        const int ready = ::poll(fds, 2, 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            std::cerr << "bluetooth bridge: " << errno_message("poll") << '\n';
            return PumpResult::controller_closed;
        }
        if (ready == 0) continue;
        for (int i = 0; i < 2; ++i) {
            if ((fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                std::cerr << "bluetooth bridge: "
                          << (i == 0 ? "guest" : "controller") << " closed the link\n";
                return i == 0 ? PumpResult::guest_closed : PumpResult::controller_closed;
            }
            if ((fds[i].revents & POLLIN) == 0) continue;
            const int from = i == 0 ? client_fd : hci_fd;
            const int to = i == 0 ? hci_fd : client_fd;
            const auto received = ::read(from, buffer.data(), buffer.size());
            if (received == 0) {
                return i == 0 ? PumpResult::guest_closed : PumpResult::controller_closed;
            }
            if (received < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                std::cerr << "bluetooth bridge: " << errno_message("read") << '\n';
                return i == 0 ? PumpResult::guest_closed : PumpResult::controller_closed;
            }
            std::string error;
            if (i != 0) {
                if (!write_all(to, buffer.data(), static_cast<std::size_t>(received), error)) {
                    std::cerr << "bluetooth bridge: " << error << '\n';
                    return PumpResult::guest_closed;
                }
                continue;
            }

            guest_bytes.insert(guest_bytes.end(), buffer.begin(),
                               buffer.begin() + received);
            std::size_t consumed = 0;
            while (consumed < guest_bytes.size()) {
                std::size_t packet_size = 0;
                const H4FrameState state = h4_packet_size(
                    guest_bytes.data() + consumed, guest_bytes.size() - consumed,
                    packet_size, error);
                if (state == H4FrameState::incomplete) break;
                if (state == H4FrameState::invalid) {
                    std::cerr << "bluetooth bridge: " << error << '\n';
                    return PumpResult::guest_closed;
                }
                if (!write_hci_packet(hci_fd, guest_bytes.data() + consumed,
                                      packet_size, error)) {
                    std::cerr << "bluetooth bridge: " << error << '\n';
                    return PumpResult::controller_closed;
                }
                consumed += packet_size;
            }
            if (consumed != 0) {
                guest_bytes.erase(guest_bytes.begin(), guest_bytes.begin() + consumed);
            }
            if (guest_bytes.size() > kMaximumH4Packet) {
                std::cerr << "bluetooth bridge: oversized incomplete H4 packet from guest\n";
                return PumpResult::guest_closed;
            }
        }
    }
    return PumpResult::stopping;
}

void drain_controller(int fd) {
    std::array<std::byte, 4096> buffer{};
    while (::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT) > 0) {}
}

void write_status(const std::string& path, bool ready, bool attached,
                  std::string_view reason) {
    if (path.empty()) return;
    const std::string temporary = path + ".tmp";
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    const int result = ::dprintf(fd,
                                 "schema=1\ncontroller=%s\nguest=%s\nlease=process\nreason=%.*s\n",
                                 ready ? "ready" : "unavailable",
                                 attached ? "attached" : "detached",
                                 static_cast<int>(reason.size()), reason.data());
    ::close(fd);
    if (result >= 0) {
        if (::rename(temporary.c_str(), path.c_str()) < 0) ::unlink(temporary.c_str());
    } else {
        ::unlink(temporary.c_str());
    }
}

struct Options {
    std::string socket{"/run/remarkable-android-guest/bt-hci.sock"};
    std::string address_file{"/run/remarkable-android-guest/bt-bdaddr"};
    std::string status_file{"/run/remarkable-android/bluetooth-status"};
    std::string recovery_helper{
        "/usr/lib/remarkable-android/bluetooth-recover"};
    int hci_index{0};
    int test_controller_fd{-1};
    std::chrono::milliseconds idle_probe_interval{std::chrono::seconds(1)};
    std::chrono::milliseconds startup_keepalive_window{std::chrono::seconds(90)};
    unsigned socket_uid{0};
    // AID_BLUETOOTH: the Android HAL runs as this group.
    unsigned socket_gid{1002};
    unsigned client_uid{1002};
};

bool parse(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--socket" && i + 1 < argc) options.socket = argv[++i];
        else if (argument == "--address-file" && i + 1 < argc)
            options.address_file = argv[++i];
        else if (argument == "--status-file" && i + 1 < argc)
            options.status_file = argv[++i];
        else if (argument == "--recovery-helper" && i + 1 < argc)
            options.recovery_helper = argv[++i];
        else if (argument == "--hci-index" && i + 1 < argc)
            options.hci_index = std::atoi(argv[++i]);
        else if (argument == "--socket-uid" && i + 1 < argc)
            options.socket_uid = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (argument == "--socket-gid" && i + 1 < argc)
            options.socket_gid = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (argument == "--client-uid" && i + 1 < argc)
            options.client_uid = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (argument == "--test-controller-fd" && i + 1 < argc)
            options.test_controller_fd = std::atoi(argv[++i]);
        else if (argument == "--idle-probe-ms" && i + 1 < argc)
            options.idle_probe_interval =
                std::chrono::milliseconds(std::atoi(argv[++i]));
        else if (argument == "--startup-keepalive-ms" && i + 1 < argc)
            options.startup_keepalive_window =
                std::chrono::milliseconds(std::atoi(argv[++i]));
        else
            return false;
    }
    return options.hci_index >= 0 && options.test_controller_fd >= -1 &&
           options.idle_probe_interval.count() > 0 &&
           options.startup_keepalive_window.count() > 0;
}

int claim_controller(const Options& options, std::string& error) {
    if (options.test_controller_fd >= 0) {
        const int duplicate = ::fcntl(options.test_controller_fd, F_DUPFD_CLOEXEC, 3);
        if (duplicate < 0) error = errno_message("duplicate test controller");
        return duplicate;
    }
    const int fd = open_hci_user_channel(options.hci_index, error);
    if (fd < 0) return -1;
    if (!publish_controller_address(fd, options.address_file, error)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << "Usage: rm-android-btd [--socket PATH] [--address-file PATH] "
                     "[--status-file PATH] [--recovery-helper PATH] [--hci-index N] "
                     "[--socket-uid UID] [--socket-gid GID] "
                     "[--idle-probe-ms N] [--startup-keepalive-ms N]\n";
        return 2;
    }

    std::string error;
    if (!install_signal_handler(SIGINT, stop, error) ||
        !install_signal_handler(SIGTERM, stop, error) ||
        !install_signal_handler(SIGPIPE, SIG_IGN, error)) {
        std::cerr << "bluetooth bridge: " << error << '\n';
        return 1;
    }

    std::thread reconciler;
    if (options.test_controller_fd < 0) reconciler = std::thread(reconcile_guest_bluetooth);

    int hci_fd = -1;
    int listen_fd = -1;
    bool notified = false;
    auto next_claim = std::chrono::steady_clock::now();
    auto next_idle_probe = std::chrono::steady_clock::time_point::max();
    auto keepalive_until = std::chrono::steady_clock::time_point::min();
    rm_android::BluetoothRecoveryPolicy recovery_policy;
    int consecutive_claim_failures = 0;

    const auto run_recovery = [&](rm_android::BluetoothRecoveryDecision decision) {
        const bool immediate =
            decision == rm_android::BluetoothRecoveryDecision::immediate;
        write_status(options.status_file, false, false,
                     immediate ? "recovering-radio-immediate" : "recovering-radio");
        std::cerr << "bluetooth bridge: cycling the combo radio after "
                  << (immediate ? "a failed post-recovery guest startup"
                                : "a wedged-controller claim")
                  << '\n';
        const bool recovered = recover_controller(options.recovery_helper);
        const auto finished = std::chrono::steady_clock::now();
        recovery_policy.note_recovery_finished(finished, decision, recovered);
        std::cerr << "bluetooth bridge: combo-radio recovery "
                  << (recovered ? "completed" : "failed") << '\n';
        if (recovered) consecutive_claim_failures = 0;
        return recovered;
    };

    while (running) {
        if (hci_fd < 0 && std::chrono::steady_clock::now() >= next_claim) {
            // A recovery can pass Reset + Read BD_ADDR yet still fail the
            // fuller Android Controller startup. A short-lived guest session
            // schedules one bounded second cycle before another claim; it is
            // the sole exception to the five-minute hardware cooldown.
            const auto forced = recovery_policy.decide(
                std::chrono::steady_clock::now(), false);
            if (options.test_controller_fd < 0 &&
                forced == rm_android::BluetoothRecoveryDecision::immediate) {
                std::cerr << "bluetooth bridge: newly recovered controller failed "
                             "guest startup; allowing one immediate radio retry\n";
                run_recovery(forced);
            }

            error.clear();
            hci_fd = claim_controller(options, error);
            if (hci_fd >= 0) {
                consecutive_claim_failures = 0;
                listen_fd = listen_on(options.socket, options.socket_uid,
                                      options.socket_gid, error);
                if (listen_fd < 0) {
                    std::cerr << "bluetooth bridge: " << error << '\n';
                    ::close(hci_fd);
                    hci_fd = -1;
                } else {
                    std::cerr << "bluetooth bridge: controller lease held; listening at "
                              << options.socket << " for hci" << options.hci_index << '\n';
                    const auto claimed_at = std::chrono::steady_clock::now();
                    next_idle_probe = claimed_at + options.idle_probe_interval;
                    keepalive_until = claimed_at + options.startup_keepalive_window;
                    request_guest_reconcile(true);
                    write_status(options.status_file, true, false, "ready");
                }
            } else {
                ++consecutive_claim_failures;
                std::cerr << "bluetooth bridge: " << error << " (will retry)\n";
                request_guest_reconcile(false);
                write_status(options.status_file, false, false, "claim-failed");

                const auto decision = recovery_policy.decide(
                    std::chrono::steady_clock::now(),
                    controller_recovery_candidate(error,
                                                  consecutive_claim_failures));
                if (options.test_controller_fd < 0 &&
                    decision != rm_android::BluetoothRecoveryDecision::none) {
                    if (decision == rm_android::BluetoothRecoveryDecision::immediate) {
                        std::cerr << "bluetooth bridge: newly recovered controller "
                                     "failed its next claim; allowing one immediate "
                                     "radio retry\n";
                    }
                    run_recovery(decision);
                }
            }

            if (!notified) {
                std::string notify_error;
                const std::string_view status = hci_fd >= 0
                                                    ? "READY=1\nSTATUS=Bluetooth controller leased"
                                                    : "READY=1\nSTATUS=Bluetooth degraded; retrying";
                if (!notify_service_manager(status, notify_error)) {
                    std::cerr << "bluetooth bridge: " << notify_error << '\n';
                    running = false;
                }
                notified = true;
            }
            next_claim = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        }

        if (hci_fd < 0 || listen_fd < 0) {
            ::poll(nullptr, 0, 200);
            continue;
        }

        const auto idle_now = std::chrono::steady_clock::now();
        if (idle_now < keepalive_until && idle_now >= next_idle_probe) {
            error.clear();
            if (!probe_idle_controller(hci_fd, error)) {
                std::cerr << "bluetooth bridge: clientless startup probe failed: "
                          << error << '\n';
                request_guest_reconcile(false);
                write_status(options.status_file, false, false,
                             "startup-idle-probe-failed");
                ::close(hci_fd);
                hci_fd = -1;
                ::close(listen_fd);
                listen_fd = -1;
                ::unlink(options.socket.c_str());
                ++consecutive_claim_failures;
                const auto decision = recovery_policy.decide(
                    std::chrono::steady_clock::now(),
                    controller_recovery_candidate(error,
                                                  consecutive_claim_failures));
                if (options.test_controller_fd < 0 &&
                    decision != rm_android::BluetoothRecoveryDecision::none) {
                    run_recovery(decision);
                }
                next_claim = std::chrono::steady_clock::now();
                continue;
            }
            next_idle_probe = std::chrono::steady_clock::now() +
                              options.idle_probe_interval;
        }

        pollfd waiting{listen_fd, POLLIN, 0};
        const int ready = ::poll(&waiting, 1, 500);
        if (ready < 0) {
            if (errno != EINTR)
                std::cerr << "bluetooth bridge: " << errno_message("poll(accept)") << '\n';
            continue;
        }
        if (ready == 0) continue;
        if ((waiting.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            std::cerr << "bluetooth bridge: listener failed\n";
            running = false;
            break;
        }

        const int client_fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno != EINTR && errno != EAGAIN)
                std::cerr << "bluetooth bridge: " << errno_message("accept") << '\n';
            continue;
        }
        rm::android::LocalPeerIdentity identity;
        if (!rm::android::read_local_peer_identity(client_fd, identity) ||
            !rm::android::authorize_local_uid(identity, options.client_uid)) {
            std::cerr << "bluetooth bridge: rejected unauthorized HCI peer\n";
            ::close(client_fd);
            continue;
        }
        drain_controller(hci_fd);
        std::cerr << "bluetooth bridge: guest attached to leased hci"
                  << options.hci_index << '\n';
        recovery_policy.note_guest_attached(std::chrono::steady_clock::now());
        write_status(options.status_file, true, true, "guest-attached");
        const PumpResult result = pump(client_fd, hci_fd);
        ::close(client_fd);
        if (result == PumpResult::stopping) break;

        // A synthetic reconnect works while retaining the same descriptor,
        // but the real IW612 was observed dropping every HCI Reset after a
        // full Android-container restart. Close and reclaim the user channel
        // after every guest detach. claim_controller() proves the new lease
        // with HCI Reset + Read BD_ADDR, and invokes the bounded combo-radio
        // recovery if the firmware really wedged.
        const bool guest_detached = result == PumpResult::guest_closed;
        std::cerr << "bluetooth bridge: recycling controller lease after "
                  << (guest_detached ? "guest detach" : "controller loss") << '\n';
        write_status(options.status_file, false, false,
                     guest_detached ? "guest-detached-reclaiming"
                                    : "controller-lost");
        // Suppress Android before removing the socket on every reclaim,
        // including a seemingly clean guest close. A Bluetooth-process abort
        // is indistinguishable from a normal close at the Unix transport. A
        // guest that reached this socket had an active adapter startup, so an
        // early post-recovery close counts as failed validation; the resulting
        // extra hardware cycle is strictly limited to one.
        request_guest_reconcile(false);
        if (recovery_policy.note_guest_session_ended(
                std::chrono::steady_clock::now(), true, true)) {
            std::cerr << "bluetooth bridge: short post-recovery guest session "
                         "marked for one immediate radio retry\n";
        }
        if (hci_fd >= 0) {
            ::close(hci_fd);
            hci_fd = -1;
        }
        if (listen_fd >= 0) {
            ::close(listen_fd);
            listen_fd = -1;
        }
        ::unlink(options.socket.c_str());
        next_claim = std::chrono::steady_clock::now();
    }

    if (listen_fd >= 0) ::close(listen_fd);
    if (hci_fd >= 0) ::close(hci_fd);
    ::unlink(options.socket.c_str());
    reconcile_changed.notify_all();
    if (reconciler.joinable()) reconciler.join();
    return 0;
}
