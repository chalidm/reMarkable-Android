// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/standby_image.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace rm::android {
namespace {

class FileDescriptor {
public:
    explicit FileDescriptor(int value = -1) : value_(value) {}
    ~FileDescriptor() { if (value_ >= 0) ::close(value_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    [[nodiscard]] int get() const { return value_; }
    int release() { const int value = value_; value_ = -1; return value; }

private:
    int value_;
};

bool sync_parent(const std::filesystem::path& path, std::string& error) {
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".")
                                                   : path.parent_path();
    FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.get() < 0 || ::fsync(directory.get()) < 0) {
        error = "cannot sync standby-image directory: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
}

} // namespace

bool standby_frame_has_exact_size(const std::string& path,
                                  std::size_t expected_bytes) {
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) return false;
    struct stat state {};
    return ::fstat(file.get(), &state) == 0 && S_ISREG(state.st_mode) &&
           state.st_size >= 0 &&
           static_cast<std::uintmax_t>(state.st_size) == expected_bytes;
}

bool copy_standby_frame_atomic(const std::string& source,
                               const std::string& destination,
                               std::size_t expected_bytes,
                               mode_t destination_mode,
                               std::string& error) {
    FileDescriptor input(::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat source_state {};
    if (input.get() < 0 || ::fstat(input.get(), &source_state) < 0 ||
        !S_ISREG(source_state.st_mode) || source_state.st_size < 0 ||
        static_cast<std::uintmax_t>(source_state.st_size) != expected_bytes) {
        error = "standby upload is not exactly one frame";
        return false;
    }

    const std::filesystem::path destination_path(destination);
    const auto parent = destination_path.parent_path().empty()
                            ? std::filesystem::path(".")
                            : destination_path.parent_path();
    std::error_code filesystem_error;
    std::filesystem::create_directories(parent, filesystem_error);
    if (filesystem_error) {
        error = "cannot create standby-image directory: " + filesystem_error.message();
        return false;
    }

    const std::string temporary = destination + ".next";
    static_cast<void>(::unlink(temporary.c_str()));
    FileDescriptor output(::open(temporary.c_str(),
                                 O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                 destination_mode));
    if (output.get() < 0) {
        error = "cannot create standby-image replacement: " +
                std::string(std::strerror(errno));
        return false;
    }

    bool copied = true;
    std::size_t total{};
    std::array<char, 64 * 1024> buffer{};
    while (total < expected_bytes) {
        const auto wanted = std::min(buffer.size(), expected_bytes - total);
        const auto count = ::read(input.get(), buffer.data(), wanted);
        if (count <= 0) { copied = false; break; }
        std::size_t offset{};
        while (offset < static_cast<std::size_t>(count)) {
            const auto written = ::write(output.get(), buffer.data() + offset,
                                         static_cast<std::size_t>(count) - offset);
            if (written <= 0) { copied = false; break; }
            offset += static_cast<std::size_t>(written);
        }
        if (!copied) break;
        total += static_cast<std::size_t>(count);
    }
    char extra{};
    const auto trailing = copied ? ::read(input.get(), &extra, 1) : -1;
    if (!copied || total != expected_bytes || trailing != 0 ||
        ::fchmod(output.get(), destination_mode) < 0 || ::fdatasync(output.get()) < 0) {
        const int saved_errno = errno;
        static_cast<void>(::unlink(temporary.c_str()));
        error = "cannot write complete standby image: " +
                std::string(std::strerror(saved_errno));
        return false;
    }
    const int output_fd = output.release();
    if (::close(output_fd) < 0) {
        const int saved_errno = errno;
        static_cast<void>(::unlink(temporary.c_str()));
        error = "cannot close standby-image replacement: " +
                std::string(std::strerror(saved_errno));
        return false;
    }
    if (::rename(temporary.c_str(), destination.c_str()) < 0) {
        const int saved_errno = errno;
        static_cast<void>(::unlink(temporary.c_str()));
        error = "cannot install standby image: " + std::string(std::strerror(saved_errno));
        return false;
    }
    return sync_parent(destination_path, error);
}

bool remove_standby_frame(const std::string& path, std::string& error) {
    if (::unlink(path.c_str()) < 0) {
        if (errno == ENOENT) return true;
        error = "cannot remove standby image: " + std::string(std::strerror(errno));
        return false;
    }
    return sync_parent(std::filesystem::path(path), error);
}

} // namespace rm::android
