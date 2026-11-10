// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/json_rpc.hpp"
#include "rm_android/control_auth.hpp"
#include "rm_android/usb_protocol.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef RM_ANDROID_USB_ONLINE_PATH
#define RM_ANDROID_USB_ONLINE_PATH "/sys/class/power_supply/max77963-charger/online"
#endif

// USB gadget broker (docs/USB.md). The host's configfs gadget carries the SSH
// lifeline (RNDIS for Windows, ECM for other hosts); this daemon is the only
// writer that may add or remove Android's MTP function. Windows requires one
// USB configuration before it will load its generic composite parent, so the
// MTP profile retains RNDIS in c.1 and transactionally parks stock's c.2/ECM.
// `--prepare` runs once at boot in the host mount namespace to
// create the inert ffs function and the functionfs mount the container needs
// before it starts; the serving mode never mounts anything.

namespace {
using namespace std::chrono_literals;

std::sig_atomic_t volatile running = 1;
std::sig_atomic_t volatile refresh_android_usb_state = 1;

void handle_stop(int) { running = 0; }
void handle_refresh(int) { refresh_android_usb_state = 1; }

void install_handler(int signal, void (*handler)(int)) {
    struct sigaction action {};
    action.sa_handler = handler;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    static_cast<void>(::sigaction(signal, &action, nullptr));
}

struct Options {
    std::string gadget{"/sys/kernel/config/usb_gadget/g_ether"};
    std::string ffs_instance{"mtp"};
    std::string ffs_dir{"/run/remarkable-android/usb-ffs/mtp"};
    std::string socket{"/run/remarkable-android-guest/usb-control.sock"};
    std::string status_file{"/run/remarkable-android/usb-state.json"};
    std::string restore_marker{"/run/remarkable-android/usb-restore-mtp"};
    std::string transaction_file{"/run/remarkable-android/usb-transaction"};
    std::string session_state{"/run/rm-session/state"};
    // A gadget that answers "0" gives every tablet the same USB device
    // instance on a host, which is how a connected PC ends up showing a
    // cached identity from before a rename - and how two Paper Pros
    // collide on one machine. The SoC serial is stable and unique.
    std::string serial_source{"/sys/devices/soc0/serial_number"};
    std::string network_root{"/sys/class/net"};
    std::string android_state_file{
        "/run/remarkable-android-guest/android_usb/android0/state"};
    std::string charger_online{RM_ANDROID_USB_ONLINE_PATH};
    std::string udc_state{"/sys/class/udc/ci_hdrc.0/state"};
    // 04b3:4010 is the stock Paper Pro network gadget.  Windows ships an IBM
    // INF that exact-matches that VID/PID as one device-level RNDIS adapter,
    // so it will never hand a 4010 device to usbccgp and MTP remains hidden.
    // Use a dedicated Android-only identity while MTP is present, then put
    // every externally visible descriptor back before returning to stock.
    std::string stock_product_id{"0x4010"};
    std::string mtp_product_id{"0x4017"};
    unsigned long ffs_uid{1024};
    unsigned long ffs_gid{1024};
    unsigned long client_uid{1000};
    unsigned long prepare_wait_ms{15'000};
    unsigned long ffs_wait_ms{1500};
    unsigned long settle_ms{100};
    // Match Android's reference gadget HAL: after dropping the pull-up, keep
    // it down long enough for a PC to observe a real disconnect before the
    // configuration descriptor changes underneath the same VID/PID/serial.
    unsigned long disconnect_wait_ms{100};
    unsigned long lifeline_wait_ms{10'000};
    bool prepare{};
    bool skip_mount{};
};

bool parse_number(const char* text, unsigned long& result) {
    if (text == nullptr || *text == '\0') return false;
    char* end{};
    errno = 0;
    const auto parsed = std::strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    result = parsed;
    return true;
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto string_value = [&](std::string& target) {
            if (++i >= argc) return false;
            target = argv[i];
            return true;
        };
        auto number_value = [&](unsigned long& target) {
            if (++i >= argc) return false;
            return parse_number(argv[i], target);
        };
        if (argument == "--prepare") options.prepare = true;
        else if (argument == "--skip-mount") options.skip_mount = true;
        else if (argument == "--gadget") { if (!string_value(options.gadget)) return false; }
        else if (argument == "--ffs-instance") {
            if (!string_value(options.ffs_instance)) return false;
        } else if (argument == "--ffs-dir") {
            if (!string_value(options.ffs_dir)) return false;
        } else if (argument == "--socket") {
            if (!string_value(options.socket)) return false;
        } else if (argument == "--status-file") {
            if (!string_value(options.status_file)) return false;
        } else if (argument == "--restore-marker") {
            if (!string_value(options.restore_marker)) return false;
        } else if (argument == "--transaction-file") {
            if (!string_value(options.transaction_file)) return false;
        } else if (argument == "--session-state") {
            if (!string_value(options.session_state)) return false;
        } else if (argument == "--serial-source") {
            if (!string_value(options.serial_source)) return false;
        } else if (argument == "--network-root") {
            if (!string_value(options.network_root)) return false;
        } else if (argument == "--android-state-file") {
            if (!string_value(options.android_state_file)) return false;
        } else if (argument == "--charger-online") {
            if (!string_value(options.charger_online)) return false;
        } else if (argument == "--udc-state") {
            if (!string_value(options.udc_state)) return false;
        } else if (argument == "--stock-product-id") {
            if (!string_value(options.stock_product_id)) return false;
        } else if (argument == "--mtp-product-id") {
            if (!string_value(options.mtp_product_id)) return false;
        } else if (argument == "--ffs-uid") { if (!number_value(options.ffs_uid)) return false; }
        else if (argument == "--ffs-gid") { if (!number_value(options.ffs_gid)) return false; }
        else if (argument == "--client-uid") {
            if (!number_value(options.client_uid)) return false;
        } else if (argument == "--prepare-wait-ms") {
            if (!number_value(options.prepare_wait_ms) ||
                options.prepare_wait_ms > 60'000)
                return false;
        } else if (argument == "--ffs-wait-ms") {
            if (!number_value(options.ffs_wait_ms) || options.ffs_wait_ms > 30'000)
                return false;
        } else if (argument == "--settle-ms") {
            if (!number_value(options.settle_ms) || options.settle_ms > 5'000) return false;
        } else if (argument == "--disconnect-wait-ms") {
            if (!number_value(options.disconnect_wait_ms) ||
                options.disconnect_wait_ms > 5'000)
                return false;
        } else if (argument == "--lifeline-wait-ms") {
            if (!number_value(options.lifeline_wait_ms) ||
                options.lifeline_wait_ms > 60'000)
                return false;
        } else {
            return false;
        }
    }
    auto valid_product_id = [](const std::string& value) {
        if (value.empty()) return false;
        char* end{};
        errno = 0;
        const auto parsed = std::strtoul(value.c_str(), &end, 0);
        return errno == 0 && end != value.c_str() && *end == '\0' && parsed <= 0xffff;
    };
    return !options.gadget.empty() && !options.ffs_instance.empty() &&
           valid_product_id(options.stock_product_id) &&
           valid_product_id(options.mtp_product_id) &&
           options.stock_product_id != options.mtp_product_id;
}

std::optional<std::string> read_line(const std::string& path) {
    std::ifstream input(path);
    std::string value;
    if (!input || !std::getline(input, value)) return std::nullopt;
    if (!value.empty() && value.back() == '\r') value.pop_back();
    return value;
}

bool write_file(const std::string& path, std::string_view value) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t offset{};
    while (offset < value.size()) {
        const auto count = ::write(fd, value.data() + offset, value.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    const int saved = errno;
    ::close(fd);
    errno = saved;
    // Configfs writes either take the whole value or fail; an empty value
    // (UDC detach) reports success with zero bytes on some kernels.
    return offset == value.size() || value.empty();
}

// Configfs materializes attribute files automatically when an item directory
// is created. The host integration test uses a normal temporary filesystem,
// where those files must instead be created explicitly.
bool write_materialized_file(const std::string& path, std::string_view value) {
    if (write_file(path, value)) return true;
    if (errno != ENOENT) return false;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    std::size_t offset{};
    while (offset < value.size()) {
        const auto count = ::write(fd, value.data() + offset, value.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    const int saved = errno;
    ::close(fd);
    errno = saved;
    return offset == value.size();
}

bool write_text_atomic(const std::string& path, std::string_view value) {
    const std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::out | std::ios::trunc);
        output << value;
        if (!output) return false;
    }
    if (::rename(temporary.c_str(), path.c_str()) == 0) return true;
    static_cast<void>(::unlink(temporary.c_str()));
    return false;
}

std::string parent_directory(const std::string& path) {
    const auto separator = path.rfind('/');
    if (separator == std::string::npos) return ".";
    return separator == 0 ? "/" : path.substr(0, separator);
}

bool sync_parent_directory(const std::string& path) {
    const std::string parent = parent_directory(path);
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool success = ::fsync(fd) == 0;
    const int saved = errno;
    ::close(fd);
    errno = saved;
    return success;
}

// Unlike the telemetry writer, this is a recovery record: its rename and its
// removal must survive a daemon crash.  The gadget is never detached until the
// pre-transaction snapshot is durably visible here.
bool write_text_atomic_durable(const std::string& path, std::string_view value) {
    const std::string temporary = path + ".tmp";
    const int fd = ::open(temporary.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (fd < 0) return false;
    std::size_t offset{};
    while (offset < value.size()) {
        const auto count = ::write(fd, value.data() + offset, value.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += static_cast<std::size_t>(count);
    }
    const bool written = offset == value.size() && ::fsync(fd) == 0;
    const int saved = errno;
    ::close(fd);
    errno = saved;
    if (!written || ::rename(temporary.c_str(), path.c_str()) < 0) {
        static_cast<void>(::unlink(temporary.c_str()));
        return false;
    }
    return sync_parent_directory(path);
}

bool remove_file_durable(const std::string& path) {
    if (::unlink(path.c_str()) < 0 && errno != ENOENT) return false;
    return sync_parent_directory(path);
}

bool entry_exists(const std::string& path) {
    struct stat buffer {};
    return ::lstat(path.c_str(), &buffer) == 0;
}

bool entry_is_directory(const std::string& path) {
    struct stat buffer {};
    return ::stat(path.c_str(), &buffer) == 0 && S_ISDIR(buffer.st_mode);
}

bool touch_file(const std::string& path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    return ::close(fd) == 0;
}

bool make_directories(const std::string& path, mode_t mode) {
    std::string::size_type position = 0;
    while ((position = path.find('/', position + 1)) != std::string::npos)
        if (::mkdir(path.substr(0, position).c_str(), 0755) < 0 && errno != EEXIST)
            return false;
    return ::mkdir(path.c_str(), mode) == 0 || errno == EEXIST;
}

class Broker {
  public:
    explicit Broker(Options options) : options_(std::move(options)) {
        function_ = options_.gadget + "/functions/ffs." + options_.ffs_instance;
        udc_path_ = options_.gadget + "/UDC";
        for (const char* config : {"c.1", "c.2"})
            links_.push_back(options_.gadget + "/configs/" + config + "/ffs." +
                             options_.ffs_instance);
        os_desc_config_link_ = options_.gadget + "/os_desc/c.1";
        os_desc_config_target_ = options_.gadget + "/configs/c.1";
        stock_config_ = options_.gadget + "/configs/c.2";
        stock_config_string_dir_ = stock_config_ + "/strings/0x409";
        stock_config_string_ = stock_config_string_dir_ + "/configuration";
        ecm_function_ = options_.gadget + "/functions/ecm.usb1";
        ecm_link_ = stock_config_ + "/ecm.usb1";
    }

    int prepare() const {
        if (!wait_for_gadget()) {
            std::cerr << "usbd: gadget did not become ready within "
                      << options_.prepare_wait_ms << " ms: " << options_.gadget << '\n';
            return 1;
        }
        if (::mkdir(function_.c_str(), 0755) < 0 && errno != EEXIST) {
            std::cerr << "usbd: cannot create " << function_ << ": "
                      << std::strerror(errno) << '\n';
            return 1;
        }
        if (!entry_is_directory(function_)) {
            std::cerr << "usbd: function path is not a directory: " << function_ << '\n';
            return 1;
        }
        if (!make_directories(options_.ffs_dir, 0770)) {
            std::cerr << "usbd: cannot create " << options_.ffs_dir << ": "
                      << std::strerror(errno) << '\n';
            return 1;
        }
        if (!entry_is_directory(options_.ffs_dir)) {
            std::cerr << "usbd: functionfs path is not a directory: "
                      << options_.ffs_dir << '\n';
            return 1;
        }
        if (!publish_observed_android_usb_state()) {
            // The tmpfiles seed is deliberately DISCONNECTED, so failure here
            // is safe: the serving daemon will retry without making the
            // FunctionFS preparation itself unavailable.
            std::cerr << "usbd: cannot publish initial Android USB state\n";
        }
        if (::chown(options_.ffs_dir.c_str(), static_cast<uid_t>(options_.ffs_uid),
                    static_cast<gid_t>(options_.ffs_gid)) < 0) {
            std::cerr << "usbd: cannot own " << options_.ffs_dir << ": "
                      << std::strerror(errno) << '\n';
            return 1;
        }
        if (options_.skip_mount) return 0;
        const std::string mount_options =
            "uid=" + std::to_string(options_.ffs_uid) +
            ",gid=" + std::to_string(options_.ffs_gid) +
            ",rmode=0770,fmode=0660,no_disconnect=1";
        if (::mount(options_.ffs_instance.c_str(), options_.ffs_dir.c_str(), "functionfs",
                    0, mount_options.c_str()) < 0 &&
            errno != EBUSY) {
            std::cerr << "usbd: cannot mount functionfs at " << options_.ffs_dir << ": "
                      << std::strerror(errno) << '\n';
            return 1;
        }
        return 0;
    }

    int serve() {
        install_handler(SIGINT, handle_stop);
        install_handler(SIGTERM, handle_stop);
        install_handler(SIGUSR1, handle_refresh);
        std::signal(SIGPIPE, SIG_IGN);
        if (const auto failure = recover_interrupted_transaction()) {
            last_reconcile_error_ = *failure;
            publish_status(last_reconcile_error_);
            std::cerr << "usbd: " << last_reconcile_error_ << '\n';
            return 1;
        }
        if (const auto failure = reconcile_serial_number()) {
            // A gadget that keeps its old serial still works; only the host's
            // cached identity suffers. Report and carry on rather than leave
            // the tablet without its USB lifeline.
            last_reconcile_error_ = *failure;
            std::cerr << "usbd: " << last_reconcile_error_ << '\n';
        }
        const int listener = open_socket();
        if (listener < 0) return 1;
        reconcile_stock_session();
        if (!publish_observed_android_usb_state())
            std::cerr << "usbd: cannot publish Android USB state\n";
        publish_status(last_reconcile_error_);
        const int udc_monitor = ::open(options_.udc_state.c_str(),
                                       O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (udc_monitor >= 0) consume_sysfs_notification(udc_monitor);
        auto next_state_refresh = std::chrono::steady_clock::now() + 1s;
        while (running) {
            std::array<pollfd, 2> descriptors{{
                {listener, POLLIN, 0},
                {udc_monitor, static_cast<short>(POLLPRI | POLLERR), 0},
            }};
            const nfds_t descriptor_count = udc_monitor >= 0 ? 2 : 1;
            const int ready = ::poll(descriptors.data(), descriptor_count, 100);
            if (ready < 0 && errno != EINTR) break;
            if (ready > 0 && (descriptors[0].revents & POLLIN) != 0) {
                const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
                if (client >= 0) {
                    handle_client(client);
                    ::close(client);
                }
            }
            if (udc_monitor >= 0 && ready > 0 &&
                (descriptors[1].revents & (POLLPRI | POLLERR)) != 0) {
                consume_sysfs_notification(udc_monitor);
                refresh_android_usb_state = 1;
            }
            const auto now = std::chrono::steady_clock::now();
            if (refresh_android_usb_state || now >= next_state_refresh) {
                refresh_android_usb_state = 0;
                refresh_android_usb_state_telemetry();
                next_state_refresh = now + 1s;
            }
            service_lifeline_validation();
            reconcile_stock_session();
        }
        if (pending_validation_) {
            const bool restored = restore_snapshot(pending_validation_->snapshot) &&
                                  clear_transaction();
            last_reconcile_error_ = restored
                                        ? "stopped during network validation; previous USB state restored"
                                        : "stopped during network validation; USB rollback remains pending";
            pending_validation_.reset();
        }
        if (udc_monitor >= 0) ::close(udc_monitor);
        ::close(listener);
        static_cast<void>(::unlink(options_.socket.c_str()));
        publish_status("stopped");
        return 0;
    }

  private:
    Options options_;
    std::string function_;
    std::string udc_path_;
    std::vector<std::string> links_;
    std::string os_desc_config_link_;
    std::string os_desc_config_target_;
    std::string stock_config_;
    std::string stock_config_string_dir_;
    std::string stock_config_string_;
    std::string ecm_function_;
    std::string ecm_link_;
    bool stock_cleanup_attempted_{};
    std::string last_reconcile_error_;
    mutable std::string last_mutation_error_;

    enum class LinkState { absent, correct, wrong };
    enum class GadgetProfile { stock, mtp, unknown };

    struct Snapshot {
        std::string udc;
        std::array<LinkState, 2> links;
        GadgetProfile profile{GadgetProfile::unknown};
    };

    struct PendingValidation {
        Snapshot snapshot;
        std::chrono::steady_clock::time_point deadline;
        std::optional<std::uint64_t> rx_packets_before;
        bool saw_carrier_down{};
    };

    std::optional<PendingValidation> pending_validation_;

    std::optional<bool> charger_is_online() const {
        const auto value = read_line(options_.charger_online);
        if (!value) return std::nullopt;
        if (*value == "0") return false;
        if (*value == "1") return true;
        return std::nullopt;
    }

    std::optional<rm::android::usb::AndroidUsbState>
    observed_android_usb_state() const {
        const auto online = charger_is_online();
        if (!online) return std::nullopt;
        auto udc = read_line(options_.udc_state).value_or("");
        for (char& character : udc)
            character = static_cast<char>(std::tolower(
                static_cast<unsigned char>(character)));
        return rm::android::usb::android_usb_state(*online, udc);
    }

    bool publish_android_usb_state(rm::android::usb::AndroidUsbState state) const {
        const std::string_view name = rm::android::usb::android_usb_state_name(state);
        if (read_line(options_.android_state_file).value_or("") == name) return true;
        if (!make_directories(parent_directory(options_.android_state_file), 0755))
            return false;
        return write_text_atomic(options_.android_state_file,
                                 std::string(name) + "\n");
    }

    bool publish_observed_android_usb_state() const {
        const auto state = observed_android_usb_state();
        return state && publish_android_usb_state(*state);
    }

    void refresh_android_usb_state_telemetry() const {
        const auto previous = read_line(options_.android_state_file);
        if (!publish_observed_android_usb_state()) return;
        if (read_line(options_.android_state_file) != previous)
            publish_status(last_reconcile_error_);
    }

    bool publish_android_usb_transition() const {
        const auto online = charger_is_online();
        if (!online) return false;
        return publish_android_usb_state(
            *online ? rm::android::usb::AndroidUsbState::connected
                    : rm::android::usb::AndroidUsbState::disconnected);
    }

    bool pulse_android_usb_state() const {
        if (!publish_android_usb_transition()) return false;
        // Directory inotify consumers read the file after the event arrives.
        // Keep the transitional inode visible long enough that CONNECTED and
        // CONFIGURED cannot collapse into one read on an idempotent request.
        std::this_thread::sleep_for(50ms);
        return publish_observed_android_usb_state();
    }

    static void consume_sysfs_notification(int fd) {
        if (::lseek(fd, 0, SEEK_SET) < 0) return;
        std::array<char, 64> value{};
        while (::read(fd, value.data(), value.size()) < 0 && errno == EINTR) {}
    }

    bool mutation_failed(std::string_view step) const {
        const int saved = errno;
        last_mutation_error_ = std::string(step);
        if (saved != 0) {
            last_mutation_error_ += ": ";
            last_mutation_error_ += std::strerror(saved);
        }
        return false;
    }

    bool gadget_ready_for_prepare() const {
        return entry_is_directory(options_.gadget) &&
               entry_is_directory(options_.gadget + "/functions") &&
               entry_exists(udc_path_);
    }

    bool wait_for_gadget() const {
        if (gadget_ready_for_prepare()) return true;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options_.prepare_wait_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(50ms);
            if (gadget_ready_for_prepare()) return true;
        }
        return gadget_ready_for_prepare();
    }

    LinkState inspect_link(const std::string& link,
                           const std::string& expected) const {
        struct stat link_entry {};
        if (::lstat(link.c_str(), &link_entry) < 0)
            return errno == ENOENT ? LinkState::absent : LinkState::wrong;
        if (!S_ISLNK(link_entry.st_mode)) return LinkState::wrong;
        struct stat actual_target {};
        struct stat expected_target {};
        if (::stat(link.c_str(), &actual_target) < 0 ||
            ::stat(expected.c_str(), &expected_target) < 0)
            return LinkState::wrong;
        return actual_target.st_dev == expected_target.st_dev &&
                       actual_target.st_ino == expected_target.st_ino
                   ? LinkState::correct
                   : LinkState::wrong;
    }

    bool correct_link(const std::string& link, const std::string& expected) const {
        return inspect_link(link, expected) == LinkState::correct;
    }

    std::optional<unsigned long> read_number_attribute(const std::string& path) const {
        const auto value = read_line(path);
        if (!value) return std::nullopt;
        char* end{};
        errno = 0;
        const auto parsed = std::strtoul(value->c_str(), &end, 0);
        while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
            ++end;
        if (errno != 0 || end == value->c_str() || (end && *end != '\0'))
            return std::nullopt;
        return parsed;
    }

    std::optional<unsigned long> read_hex_attribute(const std::string& path) const {
        const auto value = read_line(path);
        if (!value) return std::nullopt;
        char* end{};
        errno = 0;
        // The configfs RNDIS class attributes are exposed as bare hexadecimal
        // bytes (for example "e0" and "01"), unlike the gadget-level
        // descriptors which accept and return 0x-prefixed numbers.
        const auto parsed = std::strtoul(value->c_str(), &end, 16);
        while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
            ++end;
        if (errno != 0 || end == value->c_str() || (end && *end != '\0'))
            return std::nullopt;
        return parsed;
    }

    std::string read_text_attribute(const std::string& path) const {
        auto value = read_line(path).value_or("");
        const auto nul = value.find('\0');
        if (nul != std::string::npos) value.resize(nul);
        while (!value.empty() &&
               (value.back() == ' ' || value.back() == '\t' ||
                value.back() == '\r' || value.back() == '\n'))
            value.pop_back();
        return value;
    }

    bool attribute_is(const char* name, unsigned long expected) const {
        return read_number_attribute(options_.gadget + "/" + name) == expected;
    }

    bool rndis_attribute_is(const char* name, unsigned long expected) const {
        return read_hex_attribute(options_.gadget +
                                  "/functions/rndis.usb0/" + name) == expected;
    }

    bool stock_config_matches() const {
        return entry_is_directory(stock_config_) &&
               read_number_attribute(stock_config_ + "/MaxPower") == 500 &&
               read_number_attribute(stock_config_ + "/bmAttributes") == 0x80 &&
               read_text_attribute(stock_config_string_) == "ECM" &&
               inspect_link(ecm_link_, ecm_function_) == LinkState::correct;
    }

    // Remove only the known stock c.2 contents. A foreign link at either
    // broker-owned name makes the operation fail closed. The unlink fallbacks
    // for attribute files are exercised only by the normal-filesystem smoke
    // test; real configfs removes those virtual files with their parent item.
    bool remove_stock_config() const {
        if (!entry_exists(stock_config_)) return true;
        const LinkState ecm = inspect_link(ecm_link_, ecm_function_);
        const LinkState mtp = inspect_link(links_[1], function_);
        if (ecm == LinkState::wrong || mtp == LinkState::wrong) {
            errno = 0;
            return mutation_failed("c.2 contains a foreign function link");
        }
        if (ecm == LinkState::correct && ::unlink(ecm_link_.c_str()) < 0)
            return mutation_failed("unlink c.2 ECM");
        if (mtp == LinkState::correct && ::unlink(links_[1].c_str()) < 0)
            return mutation_failed("unlink stale c.2 MTP");

        if (entry_exists(stock_config_string_dir_) &&
            ::rmdir(stock_config_string_dir_.c_str()) < 0) {
            if (errno != ENOTEMPTY || ::unlink(stock_config_string_.c_str()) < 0 ||
                ::rmdir(stock_config_string_dir_.c_str()) < 0)
                return mutation_failed("remove c.2 configuration string");
        }
        // configfs treats the intermediate strings directory as part of the
        // configuration item.  In the regular-filesystem integration model it
        // is a materialized empty directory and must be removed explicitly.
        // Ignore failure here: a foreign entry is still caught by the c.2
        // postcondition below, while real configfs may reject this rmdir.
        static_cast<void>(::rmdir((stock_config_ + "/strings").c_str()));
        if (::rmdir(stock_config_.c_str()) < 0) {
            if (errno != ENOTEMPTY ||
                (::unlink((stock_config_ + "/MaxPower").c_str()) < 0 &&
                 errno != ENOENT) ||
                (::unlink((stock_config_ + "/bmAttributes").c_str()) < 0 &&
                 errno != ENOENT) ||
                ::rmdir(stock_config_.c_str()) < 0)
                return mutation_failed("remove c.2 configuration");
        }
        if (entry_exists(stock_config_)) {
            errno = 0;
            return mutation_failed("c.2 remains after removal");
        }
        return true;
    }

    bool ensure_stock_config() const {
        if (stock_config_matches()) return true;
        if (entry_exists(stock_config_) && !remove_stock_config()) return false;
        if (::mkdir(stock_config_.c_str(), 0755) < 0 && errno != EEXIST)
            return mutation_failed("create stock c.2");
        if (!write_materialized_file(stock_config_ + "/MaxPower", "500"))
            return mutation_failed("restore c.2 MaxPower");
        if (!write_materialized_file(stock_config_ + "/bmAttributes", "0x80"))
            return mutation_failed("restore c.2 bmAttributes");
        if (!make_directories(stock_config_string_dir_, 0755))
            return mutation_failed("restore c.2 string directory");
        if (!write_materialized_file(stock_config_string_, "ECM"))
            return mutation_failed("restore c.2 configuration string");
        if (::symlink(ecm_function_.c_str(), ecm_link_.c_str()) < 0)
            return mutation_failed("restore c.2 ECM link");
        if (!stock_config_matches()) {
            errno = 0;
            return mutation_failed("stock c.2 postcondition");
        }
        return true;
    }

    bool profile_support_is_present() const {
        for (const char* path : {
                 "/idProduct",
                 "/bDeviceClass",
                 "/bDeviceSubClass",
                 "/bDeviceProtocol",
                 "/os_desc/use",
                 "/os_desc/b_vendor_code",
                 "/os_desc/qw_sign",
                 "/functions/rndis.usb0/class",
                 "/functions/rndis.usb0/subclass",
                 "/functions/rndis.usb0/protocol",
                 "/functions/rndis.usb0/os_desc/interface.rndis/compatible_id",
                 "/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id",
             })
            if (!entry_exists(options_.gadget + path)) return false;
        return entry_is_directory(os_desc_config_target_) &&
               entry_is_directory(options_.gadget + "/configs") &&
               entry_is_directory(ecm_function_);
    }

    bool profile_matches(GadgetProfile profile) const {
        if (!profile_support_is_present()) return false;
        char* end{};
        errno = 0;
        const auto stock_product = std::strtoul(options_.stock_product_id.c_str(), &end, 0);
        if (errno != 0 || !end || *end != '\0') return false;
        errno = 0;
        const auto mtp_product = std::strtoul(options_.mtp_product_id.c_str(), &end, 0);
        if (errno != 0 || !end || *end != '\0') return false;
        const LinkState os_link =
            inspect_link(os_desc_config_link_, os_desc_config_target_);
        if (profile == GadgetProfile::stock)
            return attribute_is("idProduct", stock_product) &&
                   attribute_is("bDeviceClass", 0x00) &&
                   attribute_is("bDeviceSubClass", 0x00) &&
                   attribute_is("bDeviceProtocol", 0x00) &&
                   // Measured on untouched 3.28: the RNDIS function itself
                   // retains CDC control-model 02/06/00 even though the
                   // device-level tuple is 00/00/00. Do not confuse the two
                   // or a genuine stock topology is rejected as foreign.
                   rndis_attribute_is("class", 0x02) &&
                   rndis_attribute_is("subclass", 0x06) &&
                   rndis_attribute_is("protocol", 0x00) &&
                   attribute_is("os_desc/use", 0) &&
                   os_link == LinkState::absent && stock_config_matches();
        if (profile == GadgetProfile::mtp)
            return attribute_is("idProduct", mtp_product) &&
                   attribute_is("bDeviceClass", 0xef) &&
                   attribute_is("bDeviceSubClass", 0x02) &&
                   attribute_is("bDeviceProtocol", 0x01) &&
                   rndis_attribute_is("class", 0xe0) &&
                   rndis_attribute_is("subclass", 0x01) &&
                   rndis_attribute_is("protocol", 0x03) &&
                   attribute_is("os_desc/use", 1) &&
                   attribute_is("os_desc/b_vendor_code", 0xcd) &&
                   read_text_attribute(options_.gadget + "/os_desc/qw_sign") ==
                       "MSFT100" &&
                   read_text_attribute(
                       options_.gadget +
                       "/functions/rndis.usb0/os_desc/interface.rndis/compatible_id") ==
                       "RNDIS" &&
                   read_text_attribute(
                       options_.gadget +
                       "/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id") ==
                       "5162001" &&
                   os_link == LinkState::correct && !entry_exists(stock_config_);
        return false;
    }

    GadgetProfile current_profile() const {
        if (profile_matches(GadgetProfile::stock)) return GadgetProfile::stock;
        if (profile_matches(GadgetProfile::mtp)) return GadgetProfile::mtp;
        return GadgetProfile::unknown;
    }

    bool ensure_os_desc_config_link() const {
        const LinkState state =
            inspect_link(os_desc_config_link_, os_desc_config_target_);
        if (state == LinkState::correct) return true;
        if (state == LinkState::wrong) return false;
        return ::symlink(os_desc_config_target_.c_str(), os_desc_config_link_.c_str()) ==
                   0 &&
               inspect_link(os_desc_config_link_, os_desc_config_target_) ==
                   LinkState::correct;
    }

    bool remove_os_desc_config_link() const {
        const LinkState state =
            inspect_link(os_desc_config_link_, os_desc_config_target_);
        if (state == LinkState::absent) return true;
        if (state == LinkState::wrong) return false;
        if (::unlink(os_desc_config_link_.c_str()) < 0 && errno != ENOENT) return false;
        return inspect_link(os_desc_config_link_, os_desc_config_target_) ==
               LinkState::absent;
    }

    bool configure_profile(GadgetProfile profile) const {
        if (!profile_support_is_present()) {
            errno = 0;
            return mutation_failed("required gadget profile attributes are missing");
        }
        if (!write_file(options_.gadget + "/os_desc/use", "0"))
            return mutation_failed("disable Microsoft OS descriptors");
        if (!remove_os_desc_config_link())
            return mutation_failed("remove Microsoft OS descriptor config link");
        if (profile == GadgetProfile::stock) {
            // Disable Microsoft OS descriptors before removing their config
            // link.  The compatible-ID strings may remain dormant in the
            // rndis function: configfs cannot reliably shorten/clear them,
            // and use=0 keeps the stock wire image byte-for-byte unchanged.
            if (!ensure_stock_config()) return false;
            if (!write_file(options_.gadget + "/functions/rndis.usb0/class", "02") ||
                !write_file(options_.gadget + "/functions/rndis.usb0/subclass", "06") ||
                !write_file(options_.gadget + "/functions/rndis.usb0/protocol", "00"))
                return mutation_failed("restore stock RNDIS IAD tuple");
            if (!write_file(options_.gadget + "/idProduct", options_.stock_product_id) ||
                !write_file(options_.gadget + "/bDeviceClass", "0x00") ||
                !write_file(options_.gadget + "/bDeviceSubClass", "0x00") ||
                !write_file(options_.gadget + "/bDeviceProtocol", "0x00"))
                return mutation_failed("restore stock device descriptor");
            if (!profile_matches(profile)) {
                errno = 0;
                return mutation_failed("stock profile postcondition");
            }
            return true;
        }
        if (profile != GadgetProfile::mtp) {
            errno = 0;
            return mutation_failed("unknown USB descriptor profile");
        }
        if (!remove_stock_config()) return false;
        if (!write_file(options_.gadget + "/functions/rndis.usb0/class", "e0") ||
            !write_file(options_.gadget + "/functions/rndis.usb0/subclass", "01") ||
            !write_file(options_.gadget + "/functions/rndis.usb0/protocol", "03"))
            return mutation_failed("select composite RNDIS IAD tuple");
        if (!write_file(options_.gadget +
                            "/functions/rndis.usb0/os_desc/interface.rndis/compatible_id",
                        "RNDIS") ||
            !write_file(
                options_.gadget +
                    "/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id",
                "5162001"))
            return mutation_failed("select Microsoft RNDIS compatible ID");
        if (!write_file(options_.gadget + "/os_desc/b_vendor_code", "0xCD") ||
            !write_file(options_.gadget + "/os_desc/qw_sign", "MSFT100") ||
            !ensure_os_desc_config_link())
            return mutation_failed("publish Microsoft OS descriptors");
        if (!write_file(options_.gadget + "/idProduct", options_.mtp_product_id) ||
            !write_file(options_.gadget + "/bDeviceClass", "0xEF") ||
            !write_file(options_.gadget + "/bDeviceSubClass", "0x02") ||
            !write_file(options_.gadget + "/bDeviceProtocol", "0x01") ||
            !write_file(options_.gadget + "/os_desc/use", "1"))
            return mutation_failed("select Android MTP device descriptor");
        if (!profile_matches(profile)) {
            errno = 0;
            return mutation_failed("Android MTP profile postcondition");
        }
        return true;
    }

    rm::android::usb::GadgetView collect() const {
        rm::android::usb::GadgetView view;
        view.gadget_present = entry_is_directory(options_.gadget) &&
                              entry_exists(udc_path_);
        const auto session_state = read_line(options_.session_state).value_or("");
        view.session_android = session_state == "android" || session_state == "to-android";
        view.rndis_linked = correct_link(
            options_.gadget + "/configs/c.1/rndis.usb0",
            options_.gadget + "/functions/rndis.usb0");
        view.stock_config_present = entry_exists(stock_config_);
        view.ecm_linked = correct_link(ecm_link_, ecm_function_);
        const LinkState c1 = inspect_link(links_[0], function_);
        const LinkState c2 = inspect_link(links_[1], function_);
        view.mtp_c1_present = c1 != LinkState::absent;
        view.mtp_c2_present = c2 != LinkState::absent;
        view.mtp_c1_linked = c1 == LinkState::correct;
        view.mtp_c2_linked = c2 == LinkState::correct;
        view.ffs_ready = ffs_ready();
        view.udc_bound = !read_line(udc_path_).value_or("").empty();
        return view;
    }

    bool ffs_ready() const {
        for (const char* endpoint : {"/ep1", "/ep2", "/ep3"})
            if (!entry_exists(options_.ffs_dir + endpoint)) return false;
        return true;
    }

    bool wait_for_ffs() const {
        if (ffs_ready()) return true;
        const int notify = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        const int watch = notify < 0 ? -1
                                     : ::inotify_add_watch(notify, options_.ffs_dir.c_str(),
                                                           IN_CREATE | IN_ATTRIB);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options_.ffs_wait_ms);
        bool ready = ffs_ready();
        while (!ready && std::chrono::steady_clock::now() < deadline) {
            if (watch >= 0) {
                pollfd descriptor{notify, POLLIN, 0};
                if (::poll(&descriptor, 1, 100) > 0) {
                    std::array<char, 2048> events{};
                    while (::read(notify, events.data(), events.size()) > 0) {}
                }
            } else {
                std::this_thread::sleep_for(50ms);
            }
            ready = ffs_ready();
        }
        if (notify >= 0) ::close(notify);
        return ready;
    }

    bool ensure_link(std::size_t index) const {
        const LinkState state = inspect_link(links_[index], function_);
        if (state == LinkState::correct) return true;
        if (state == LinkState::wrong) return false;
        return ::symlink(function_.c_str(), links_[index].c_str()) == 0 &&
               inspect_link(links_[index], function_) == LinkState::correct;
    }

    bool remove_link(std::size_t index) const {
        const LinkState state = inspect_link(links_[index], function_);
        if (state == LinkState::absent) return true;
        if (state == LinkState::wrong) return false;
        if (::unlink(links_[index].c_str()) < 0 && errno != ENOENT) return false;
        return inspect_link(links_[index], function_) == LinkState::absent;
    }

    std::array<LinkState, 2> link_snapshot() const {
        return {inspect_link(links_[0], function_), inspect_link(links_[1], function_)};
    }

    bool links_are(bool linked) const {
        const LinkState c1 = inspect_link(links_[0], function_);
        const LinkState c2 = inspect_link(links_[1], function_);
        return linked ? c1 == LinkState::correct && c2 == LinkState::absent
                      : c1 == LinkState::absent && c2 == LinkState::absent;
    }

    bool mutate_topology(GadgetProfile profile) const {
        last_mutation_error_.clear();
        if (profile == GadgetProfile::mtp) {
            if (!remove_link(1)) return mutation_failed("remove stale c.2 MTP link");
            if (!configure_profile(profile)) return false;
            if (!ensure_link(0)) return mutation_failed("link MTP into c.1");
            if (!links_are(true)) {
                errno = 0;
                return mutation_failed("MTP link postcondition");
            }
            return true;
        }
        if (profile == GadgetProfile::stock) {
            if (!remove_link(0)) return mutation_failed("unlink MTP from c.1");
            if (!remove_link(1)) return mutation_failed("unlink MTP from c.2");
            if (!configure_profile(profile)) return false;
            if (!links_are(false)) {
                errno = 0;
                return mutation_failed("stock MTP-link postcondition");
            }
            return true;
        }
        errno = 0;
        return mutation_failed("unknown topology target");
    }

    bool restore_links(const std::array<LinkState, 2>& snapshot) const {
        bool success = true;
        for (std::size_t index = 0; index < links_.size(); ++index) {
            if (snapshot[index] == LinkState::wrong) {
                success = false;
                continue;
            }
            success = (snapshot[index] == LinkState::correct ? ensure_link(index)
                                                              : remove_link(index)) &&
                      success;
        }
        return success;
    }

    static std::string_view link_state_name(LinkState state) {
        switch (state) {
            case LinkState::absent: return "absent";
            case LinkState::correct: return "correct";
            case LinkState::wrong: return "wrong";
        }
        return "wrong";
    }

    static std::optional<LinkState> parse_link_state(std::string_view value) {
        if (value == "absent") return LinkState::absent;
        if (value == "correct") return LinkState::correct;
        return std::nullopt;
    }

    static std::string_view profile_name(GadgetProfile profile) {
        switch (profile) {
            case GadgetProfile::stock: return "stock";
            case GadgetProfile::mtp: return "mtp";
            case GadgetProfile::unknown: return "unknown";
        }
        return "unknown";
    }

    static std::optional<GadgetProfile> parse_profile(std::string_view value) {
        if (value == "stock") return GadgetProfile::stock;
        if (value == "mtp") return GadgetProfile::mtp;
        return std::nullopt;
    }

    static bool valid_udc_name(std::string_view value) {
        if (value.empty()) return false;
        for (const unsigned char character : value)
            if (!std::isalnum(character) && character != '_' && character != '-' &&
                character != '.' && character != ':')
                return false;
        return true;
    }

    bool write_transaction(const Snapshot& snapshot) const {
        const std::string record =
            "schema=2\nudc=" + snapshot.udc + "\nc1=" +
            std::string(link_state_name(snapshot.links[0])) + "\nc2=" +
            std::string(link_state_name(snapshot.links[1])) + "\nprofile=" +
            std::string(profile_name(snapshot.profile)) + "\n";
        return write_text_atomic_durable(options_.transaction_file, record);
    }

    std::optional<Snapshot> read_transaction() const {
        std::ifstream input(options_.transaction_file);
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(input, line)) lines.push_back(line);
        if (lines.size() != 4 && lines.size() != 5) return std::nullopt;
        std::string extra;
        while (std::getline(input, extra))
            if (!extra.empty()) return std::nullopt;
        constexpr std::string_view udc_prefix{"udc="};
        constexpr std::string_view c1_prefix{"c1="};
        constexpr std::string_view c2_prefix{"c2="};
        if ((lines[0] != "schema=1" && lines[0] != "schema=2") ||
            !lines[1].starts_with(udc_prefix) ||
            !lines[2].starts_with(c1_prefix) || !lines[3].starts_with(c2_prefix))
            return std::nullopt;
        Snapshot snapshot;
        snapshot.udc = lines[1].substr(udc_prefix.size());
        const auto c1 = parse_link_state(
            std::string_view(lines[2]).substr(c1_prefix.size()));
        const auto c2 = parse_link_state(
            std::string_view(lines[3]).substr(c2_prefix.size()));
        if (!valid_udc_name(snapshot.udc) || !c1 || !c2) return std::nullopt;
        snapshot.links = {*c1, *c2};
        if (lines[0] == "schema=1") {
            if (lines.size() != 4) return std::nullopt;
            // A schema-1 broker never changed descriptors.  Upgrade its
            // snapshot to the consistent profile matching the saved links.
            snapshot.profile = *c1 == LinkState::correct &&
                                       *c2 == LinkState::correct
                                   ? GadgetProfile::mtp
                                   : GadgetProfile::stock;
        } else {
            constexpr std::string_view profile_prefix{"profile="};
            if (lines.size() != 5 || !lines[4].starts_with(profile_prefix))
                return std::nullopt;
            const auto profile = parse_profile(
                std::string_view(lines[4]).substr(profile_prefix.size()));
            if (!profile) return std::nullopt;
            snapshot.profile = *profile;
        }
        return snapshot;
    }

    bool clear_transaction() const {
        return remove_file_durable(options_.transaction_file);
    }

    bool wait_for_udc(std::string_view expected) const {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options_.settle_ms);
        do {
            if (read_line(udc_path_).value_or("\xff") == expected) return true;
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(10ms);
        } while (running);
        return read_line(udc_path_).value_or("\xff") == expected;
    }

    bool network_carrier_up() const {
        for (const char* interface : {"usb0", "usb1"})
            if (read_line(options_.network_root + "/" + interface + "/carrier")
                    .value_or("0") == "1")
                return true;
        return false;
    }

    std::optional<std::uint64_t> network_rx_packets() const {
        std::uint64_t total{};
        bool found{};
        for (const char* interface : {"usb0", "usb1"}) {
            const auto value = read_line(options_.network_root + "/" + interface +
                                         "/statistics/rx_packets");
            if (!value) continue;
            char* end{};
            errno = 0;
            const auto parsed = std::strtoull(value->c_str(), &end, 10);
            if (errno != 0 || end == value->c_str() || *end != '\0') return std::nullopt;
            total += parsed;
            found = true;
        }
        return found ? std::optional<std::uint64_t>{total} : std::nullopt;
    }

    bool wait_for_carrier_down() const {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options_.settle_ms);
        do {
            if (!network_carrier_up()) return true;
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(10ms);
        } while (running);
        return !network_carrier_up();
    }

    void hold_disconnected() const {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(options_.disconnect_wait_ms));
    }

    bool links_match(const std::array<LinkState, 2>& expected) const {
        return link_snapshot() == expected;
    }

    bool lifeline_topology_is_intact(GadgetProfile profile) const {
        const auto view = collect();
        if (profile == GadgetProfile::stock) return view.stock_lifeline_intact();
        if (profile == GadgetProfile::mtp) return view.mtp_lifeline_intact();
        return false;
    }

    bool restore_snapshot(const Snapshot& snapshot) const {
        const auto current_udc = read_line(udc_path_);
        if (!current_udc || (!current_udc->empty() && *current_udc != snapshot.udc))
            return false;

        // A crash can land before the detach or after a completed rollback.
        // In either case the recovery record can be retired without causing
        // another needless USB reset.
        if (*current_udc == snapshot.udc && links_match(snapshot.links) &&
            profile_matches(snapshot.profile) &&
            lifeline_topology_is_intact(snapshot.profile))
            return true;

        if (!current_udc->empty()) {
            if (!write_file(udc_path_, "\n") || !wait_for_udc("")) return false;
        }
        hold_disconnected();
        if (!configure_profile(snapshot.profile) || !restore_links(snapshot.links) ||
            !lifeline_topology_is_intact(snapshot.profile))
            return false;
        if (!write_file(udc_path_, snapshot.udc) || !wait_for_udc(snapshot.udc))
            return false;
        return links_match(snapshot.links) && profile_matches(snapshot.profile) &&
               lifeline_topology_is_intact(snapshot.profile);
    }

    // Publishes the hardware serial as the gadget's iSerialNumber. Descriptor
    // strings only reach the wire on the next enumeration, so the change runs
    // as an ordinary transaction: snapshot, detach, write, reattach, verify
    // the lifeline. It happens once per boot at most - a matching serial is
    // left alone - and deliberately before the control socket accepts anyone,
    // so the single re-enumeration lands while the link is still coming up
    // rather than under a live session.
    std::optional<std::string> reconcile_serial_number() {
        const auto desired = read_line(options_.serial_source);
        if (!desired || desired->empty()) return std::nullopt;
        const std::string path = options_.gadget + "/strings/0x409/serialnumber";
        if (read_line(path).value_or("") == *desired) return std::nullopt;
        if (entry_exists(options_.transaction_file))
            return "another USB transaction is pending; serial left unchanged";

        const auto saved_udc = read_line(udc_path_).value_or("");
        if (saved_udc.empty()) return "gadget has no bound controller";
        const auto initial_links = link_snapshot();
        const GadgetProfile initial_profile = current_profile();
        if (initial_profile == GadgetProfile::unknown)
            return "USB descriptor profile is neither stock nor Android MTP";
        const Snapshot snapshot{saved_udc, initial_links, initial_profile};
        if (!write_transaction(snapshot))
            return "cannot record a recoverable USB transaction";
        if (!write_file(udc_path_, "\n") || !wait_for_udc(""))
            return roll_back(snapshot, "cannot detach and verify the controller");
        hold_disconnected();
        if (!write_file(path, *desired))
            return roll_back(snapshot, "cannot publish the gadget serial number");
        if (!write_file(udc_path_, saved_udc) || !wait_for_udc(saved_udc) ||
            !lifeline_topology_is_intact(initial_profile))
            return roll_back(snapshot, "gadget postcondition failed after serial update");
        if (!clear_transaction())
            return "serial number published but its recovery record cannot be cleared";
        std::cerr << "usbd: gadget serial number published\n";
        return std::nullopt;
    }

    std::optional<std::string> recover_interrupted_transaction() {
        if (!entry_exists(options_.transaction_file)) return std::nullopt;
        const auto snapshot = read_transaction();
        if (!snapshot)
            return "USB recovery record is malformed; refusing to mutate the gadget";
        if (!restore_snapshot(*snapshot))
            return "cannot restore an interrupted USB transaction; recovery will retry";
        if (!clear_transaction())
            return "USB topology was restored but its recovery record cannot be cleared";
        return std::nullopt;
    }

    std::optional<std::string> roll_back(const Snapshot& snapshot,
                                         std::string_view failure) {
        const bool restored = restore_snapshot(snapshot);
        const bool cleared = restored && clear_transaction();
        const bool state_published = restored && publish_observed_android_usb_state();
        if (cleared && state_published)
            return std::string(failure) + "; previous USB state restored";
        if (cleared)
            return std::string(failure) +
                   "; previous USB topology restored but Android state publication failed";
        return std::string(failure) +
               "; automatic rollback remains pending and the broker will retry";
    }

    // The one transition that is visible on the wire. Detach, mutate, reattach;
    // any failure restores the exact pre-transaction links and controller. A
    // durable snapshot also makes that guarantee survive SIGKILL or a crash.
    std::optional<std::string> apply(rm::android::usb::Action action) {
        if (entry_exists(options_.transaction_file))
            return "another USB transaction or recovery is still pending";
        const auto saved_udc = read_line(udc_path_).value_or("");
        if (saved_udc.empty()) return "gadget has no bound controller";
        const auto initial_links = link_snapshot();
        for (const LinkState state : initial_links)
            if (state == LinkState::wrong)
                return "an MTP config entry does not target the broker function";
        const GadgetProfile initial_profile = current_profile();
        if (initial_profile == GadgetProfile::unknown)
            return "USB descriptor profile is neither the stock nor Android MTP profile";
        const Snapshot snapshot{saved_udc, initial_links, initial_profile};
        const bool carrier_was_up = network_carrier_up();
        const auto rx_packets_before = network_rx_packets();
        if (!write_transaction(snapshot))
            return "cannot record a recoverable USB transaction";
        if (!publish_android_usb_transition())
            return roll_back(snapshot,
                             "cannot publish the stable USB transition state");

        // A bare newline is the detach idiom (`echo > UDC`); a zero-byte
        // write is not guaranteed to reach the store callback at all.
        if (!write_file(udc_path_, "\n") || !wait_for_udc(""))
            return roll_back(snapshot, "cannot detach and verify the controller");
        const bool saw_carrier_down = !carrier_was_up || wait_for_carrier_down();
        hold_disconnected();
        const bool want_linked = action == rm::android::usb::Action::link;
        const GadgetProfile wanted_profile = want_linked ? GadgetProfile::mtp
                                                         : GadgetProfile::stock;
        if (!mutate_topology(wanted_profile)) {
            const std::string failure = last_mutation_error_.empty()
                                            ? "cannot update the gadget configuration"
                                            : "cannot update the gadget configuration: " +
                                                  last_mutation_error_;
            return roll_back(snapshot, failure);
        }
        if (!write_file(udc_path_, saved_udc)) {
            return roll_back(snapshot, "cannot reattach the requested gadget");
        }
        const auto post = collect();
        const bool postcondition = post.udc_bound &&
                                   wait_for_udc(saved_udc) &&
                                   links_are(want_linked) &&
                                   profile_matches(wanted_profile) &&
                                   lifeline_topology_is_intact(wanted_profile);
        if (!postcondition)
            return roll_back(snapshot, "gadget postcondition failed");
        if (!publish_observed_android_usb_state())
            return roll_back(snapshot, "cannot publish the resulting USB state");

        // A configfs/UDC postcondition does not prove that the attached PC
        // accepted the new composite or brought RNDIS back. If a network
        // carrier was up before an MTP arm, keep the rollback record until a
        // real down/up edge and received traffic are observed. The RPC can
        // return immediately; the
        // event loop rolls back to the known stock network-only topology if
        // the network does not recover before the deadline.
        if (want_linked && carrier_was_up) {
            pending_validation_ = PendingValidation{
                snapshot,
                std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(options_.lifeline_wait_ms),
                rx_packets_before,
                saw_carrier_down,
            };
            return std::nullopt;
        }
        if (!clear_transaction())
            return roll_back(snapshot, "cannot commit the USB transaction");
        return std::nullopt;
    }

    void service_lifeline_validation() {
        if (!pending_validation_) return;
        const auto session = read_line(options_.session_state).value_or("");
        const bool session_android = session == "android" || session == "to-android";
        if (!session_android) {
            const auto snapshot = pending_validation_->snapshot;
            pending_validation_.reset();
            last_reconcile_error_ =
                roll_back(snapshot,
                          "Android session ended during USB network validation")
                    .value_or("");
            publish_status(last_reconcile_error_);
            return;
        }

        const bool carrier_up = network_carrier_up();
        if (!carrier_up) pending_validation_->saw_carrier_down = true;
        const auto rx_packets = network_rx_packets();
        const bool traffic_returned = pending_validation_->rx_packets_before &&
                                      rx_packets &&
                                      *rx_packets > *pending_validation_->rx_packets_before;
        if (pending_validation_->saw_carrier_down && carrier_up && traffic_returned) {
            const auto snapshot = pending_validation_->snapshot;
            pending_validation_.reset();
            if (clear_transaction()) {
                last_reconcile_error_.clear();
            } else {
                last_reconcile_error_ =
                    roll_back(snapshot,
                              "network recovered but the USB transaction could not commit")
                        .value_or("");
            }
            publish_status(last_reconcile_error_);
            return;
        }
        if (std::chrono::steady_clock::now() < pending_validation_->deadline) return;

        const auto snapshot = pending_validation_->snapshot;
        pending_validation_.reset();
        last_reconcile_error_ =
            roll_back(snapshot,
                      "USB network traffic did not recover after enabling MTP")
                .value_or("");
        publish_status(last_reconcile_error_);
    }

    std::string handle(const rm::android::JsonRpcRequest& request,
                       bool privileged) {
        using namespace rm::android;
        if (request.method == "usb.getFunctions") {
            const auto view = collect();
            const GadgetProfile profile = current_profile();
            const bool mtp_ready = view.mtp_fully_linked() &&
                                   profile == GadgetProfile::mtp;
            const bool mtp_partial = !mtp_ready &&
                                     (view.mtp_any_present() ||
                                      profile == GadgetProfile::mtp ||
                                      !view.stock_config_present);
            return json_rpc_result(request, std::string("{\"mtp\":") +
                                                (mtp_ready ? "true" : "false") +
                                                ",\"partial\":" +
                                                (mtp_partial ? "true" : "false") +
                                                "}");
        }
        if (request.method == "usb.setFunctions") {
            const auto mtp = json_integer_field(request.raw, "mtp");
            if (!mtp || (*mtp != 0 && *mtp != 1))
                return json_rpc_error(request, -32602, "mtp (0 or 1) is required");
            if (pending_validation_) {
                publish_status("network-validation-pending");
                return json_rpc_error(request, -32074,
                                      "a USB network validation is still pending");
            }
            const bool want = *mtp == 1;
            if (want && !wait_for_ffs()) {
                publish_status("ffs-not-ready");
                return json_rpc_error(request, -32072,
                                      "guest MTP descriptors are not ready");
            }
            const auto view = collect();
            const auto decision = usb::assess_set_mtp(view, want,
                                                       privileged && !want);
            if (decision.reason != usb::BlockReason::none) {
                publish_status(std::string(usb::block_reason_name(decision.reason)));
                const int code = decision.reason == usb::BlockReason::wrong_session
                                     ? -32071
                                     : decision.reason == usb::BlockReason::ffs_not_ready
                                           ? -32072
                                           : -32070;
                return json_rpc_error(request, code,
                                      std::string("blocked: ") +
                                          std::string(usb::block_reason_name(
                                          decision.reason)));
            }
            if (privileged && !want && view.mtp_any_linked() &&
                !touch_file(options_.restore_marker)) {
                publish_status("cannot record pending MTP restore");
                return json_rpc_error(request, -32073,
                                      "cannot record pending MTP restore");
            }
            auto action = decision.action;
            if (action == usb::Action::none &&
                !profile_matches(want ? GadgetProfile::mtp : GadgetProfile::stock))
                action = want ? usb::Action::link : usb::Action::unlink;
            if (action != usb::Action::none) {
                if (const auto failure = apply(action)) {
                    publish_status(*failure);
                    return json_rpc_error(request, -32073, *failure);
                }
            } else if (!pulse_android_usb_state()) {
                publish_status("cannot refresh Android USB state");
                return json_rpc_error(request, -32073,
                                      "cannot refresh Android USB state");
            }
            // A successful re-arm consumed the transition marker. A guest
            // selection of no-data also supersedes any stale marker, while a
            // root disarm preserves it for the return leg.
            const bool stable_android =
                read_line(options_.session_state).value_or("") == "android";
            if (want || (!privileged && stable_android)) {
                if (::unlink(options_.restore_marker.c_str()) < 0 && errno != ENOENT) {
                    publish_status("cannot clear pending MTP restore");
                    return json_rpc_error(request, -32073,
                                          "cannot clear pending MTP restore");
                }
            }
            publish_status("");
            return json_rpc_result(request, std::string("{\"mtp\":") +
                                                (want ? "true" : "false") + "}");
        }
        return json_rpc_error(request, -32601, "unknown method");
    }

    void reconcile_stock_session() {
        const auto view = collect();
        if (view.session_android) {
            stock_cleanup_attempted_ = false;
            last_reconcile_error_.clear();
            return;
        }
        const GadgetProfile profile = current_profile();
        const bool stable_stock = !view.mtp_any_present() &&
                                  profile == GadgetProfile::stock &&
                                  view.stock_lifeline_intact();
        if (stable_stock || stock_cleanup_attempted_)
            return;
        const auto decision = rm::android::usb::assess_set_mtp(view, false, true);
        // The gadget can legitimately still be coming up at daemon start.
        // Retry these read-only preconditions; perform at most one actual
        // detach per stock-session epoch.
        if (decision.reason == rm::android::usb::BlockReason::udc_unbound ||
            decision.reason == rm::android::usb::BlockReason::gadget_missing)
            return;
        stock_cleanup_attempted_ = true;
        if (decision.reason != rm::android::usb::BlockReason::none) {
            last_reconcile_error_ = std::string("stock cleanup blocked: ") +
                                    std::string(rm::android::usb::block_reason_name(
                                        decision.reason));
        } else {
            auto action = decision.action;
            if (action == rm::android::usb::Action::none &&
                profile == GadgetProfile::mtp)
                action = rm::android::usb::Action::unlink;
            if (action == rm::android::usb::Action::none) {
                publish_status(last_reconcile_error_);
                return;
            }
            if (view.mtp_any_linked() && !touch_file(options_.restore_marker))
                last_reconcile_error_ = "cannot record pending MTP restore";
            else
                last_reconcile_error_ = apply(action).value_or("");
        }
        publish_status(last_reconcile_error_);
    }

    int open_socket() const {
        sockaddr_un address{};
        if (options_.socket.size() >= sizeof(address.sun_path)) {
            std::cerr << "usbd: control socket path is too long\n";
            return -1;
        }
        struct stat existing {};
        if (::lstat(options_.socket.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                std::cerr << "usbd: refusing to replace non-socket " << options_.socket
                          << '\n';
                return -1;
            }
            if (::unlink(options_.socket.c_str()) < 0) return -1;
        } else if (errno != ENOENT) {
            return -1;
        }
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) return -1;
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, options_.socket.c_str(),
                     sizeof(address.sun_path) - 1);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
            ::listen(fd, 4) < 0) {
            std::cerr << "usbd: bind " << options_.socket << ": " << std::strerror(errno)
                      << '\n';
            ::close(fd);
            return -1;
        }
        if (::chown(options_.socket.c_str(), static_cast<uid_t>(-1),
                    static_cast<gid_t>(options_.client_uid)) < 0 ||
            ::chmod(options_.socket.c_str(), 0660) < 0) {
            std::cerr << "usbd: cannot secure control socket: " << std::strerror(errno)
                      << '\n';
            ::close(fd);
            return -1;
        }
        return fd;
    }

    void handle_client(int client) {
        rm::android::LocalPeerIdentity identity;
        if (!rm::android::read_local_peer_identity(client, identity) ||
            !rm::android::authorize_local_uid(identity, options_.client_uid))
            return;
        timeval timeout{2, 0};
        static_cast<void>(::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                       sizeof(timeout)));
        static_cast<void>(::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                                       sizeof(timeout)));
        std::array<char, 16384> buffer{};
        const auto count = ::recv(client, buffer.data(), buffer.size() - 1, 0);
        if (count <= 0) return;
        std::string_view line(buffer.data(), static_cast<std::size_t>(count));
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' ||
                                 line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        std::string error;
        const auto request = rm::android::parse_json_rpc_request(line, error);
        std::string reply;
        if (!request) {
            rm::android::JsonRpcRequest invalid;
            reply = rm::android::json_rpc_error(invalid, -32700, error);
        } else {
            reply = handle(*request,
                           identity.uid == 0 && identity.same_pid_namespace);
        }
        reply.push_back('\n');
        static_cast<void>(::send(client, reply.data(), reply.size(), MSG_NOSIGNAL));
    }

    void publish_status(std::string_view last_error) const {
        const auto view = collect();
        const GadgetProfile profile = current_profile();
        const bool mtp_ready = view.mtp_fully_linked() &&
                               profile == GadgetProfile::mtp;
        const bool lifeline = lifeline_topology_is_intact(profile);
        const bool mtp_partial = !mtp_ready &&
                                 (view.mtp_any_present() ||
                                  profile == GadgetProfile::mtp ||
                                  !view.stock_config_present);
        const std::string android_state =
            read_line(options_.android_state_file).value_or("UNKNOWN");
        std::string status = std::string("{\"schema\":2,\"mtp\":") +
                             (mtp_ready ? "true" : "false") +
                             ",\"mtpPartial\":" +
                             (mtp_partial ? "true" : "false") +
                             ",\"profile\":\"" +
                             std::string(profile_name(profile)) + "\"" +
                             ",\"lifeline\":" +
                             (lifeline ? "true" : "false") +
                             ",\"udcBound\":" + (view.udc_bound ? "true" : "false") +
                             ",\"ffsReady\":" + (view.ffs_ready ? "true" : "false") +
                             ",\"sessionAndroid\":" +
                             (view.session_android ? "true" : "false") +
                             ",\"restorePending\":" +
                             (entry_exists(options_.restore_marker) ? "true" : "false") +
                             ",\"transactionPending\":" +
                             (entry_exists(options_.transaction_file) ? "true" : "false") +
                             ",\"networkValidationPending\":" +
                             (pending_validation_ ? "true" : "false") +
                             ",\"androidState\":\"" +
                             rm::android::json_escape(android_state) + "\"" +
                             ",\"lastError\":\"" + rm::android::json_escape(last_error) +
                             "\"}\n";
        static_cast<void>(write_text_atomic(options_.status_file, status));
    }
};

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::cerr << "usage: rm-android-usbd [--prepare] [--skip-mount]"
                     " [--gadget PATH] [--ffs-instance NAME] [--ffs-dir PATH]"
                     " [--socket PATH] [--status-file PATH] [--restore-marker PATH]"
                     " [--transaction-file PATH] [--session-state PATH]"
                     " [--network-root PATH] [--android-state-file PATH]"
                     " [--charger-online PATH] [--udc-state PATH]"
                     " [--stock-product-id ID]"
                     " [--mtp-product-id ID]"
                     " [--ffs-uid N] [--ffs-gid N] [--client-uid N]"
                     " [--prepare-wait-ms N] [--ffs-wait-ms N] [--settle-ms N]"
                     " [--disconnect-wait-ms N] [--lifeline-wait-ms N]\n";
        return 2;
    }
    Broker broker(options);
    if (options.prepare) return broker.prepare();
    return broker.serve();
}
